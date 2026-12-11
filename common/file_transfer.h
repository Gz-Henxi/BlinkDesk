// 文件传输。
// 有文件的一方叫「源」，要文件的一方叫「收方」。源先发一份清单（文件名、大小、修改时间），收方需要时按段拉取：
// - 复制粘贴：对方在资源管理器里粘贴时，资源管理器读一段，我们就向源要一段（像远程桌面的剪贴板，RustDesk 也是这个思路）
// - 拖进窗口：被控端收到清单后自己一段段拉下来写到盘上
// 全部走已有的加密 UDP 通道。下面几样不碰网络 / 磁盘，单元测试直接测：清单编解码、路径检查、ChunkFetcher、RateCtl。
#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/clipboard_sync.h"
#include "protocol/rc_wire.h"

namespace rc {

struct FileItem {
  std::wstring name;  // 相对路径，反斜杠分隔
  uint64_t size = 0;
  uint64_t mtime = 0;  // FILETIME
  uint32_t attrs = 0;
  bool dir() const { return (attrs & wire::kFileAttrDir) != 0; }
};

struct FileList {
  uint32_t id = 0;
  wire::FilePurpose purpose = wire::FilePurpose::Clipboard;
  uint16_t drop_x = 0, drop_y = 0;
  std::vector<FileItem> items;
  uint64_t total = 0;  // 所有文件字节之和
  uint32_t file_count() const;
};

std::vector<uint8_t> EncodeFileList(const FileList& l);
// 解析并检查：项数、长度、每个路径都安全、文件夹排在里面的东西之前、total 对得上
bool DecodeFileList(const uint8_t* d, size_t n, FileList* out);
// 相对路径能不能放心地拼到本机文件夹后面：不能有 ..、盘符、冒号（数据流）、开头的斜杠、非法字符、保留名（CON 等）、末尾点或空格
bool SafeRelativePath(const std::wstring& p);
// 本机文件 / 文件夹展开成清单（文件夹递归，跳过链接点）。local 与 out->items 一一对应。失败时 err 是给人看的一句话
bool BuildFileList(const std::vector<std::wstring>& paths, FileList* out, std::vector<std::wstring>* local, std::wstring* err);
// 「a.txt」已存在就叫「a (2).txt」，文件夹同理
std::wstring UniqueName(const std::wstring& folder, const std::wstring& name);
// 人看的大小
std::wstring SizeText(uint64_t n);

// 收方拉一个文件的状态机：按 1100 字节一块，记住哪些块要过、哪些到了，从读位置往后在窗口内预取
class ChunkFetcher {
 public:
  explicit ChunkFetcher(uint64_t size);
  struct Req {
    uint64_t offset;
    uint32_t length;
    uint32_t seq;  // 请求序号（发出去当 req_id，源原样带回）
  };
  // 该发的请求：丢了的重要（resent 返回重要了几块），再在窗口内往后要新的。连续的块合成一个请求（≤ 60 块）。
  // next_seq：请求序号从这里取并递增（必须单调增；传空用临时的）
  std::vector<Req> Due(uint64_t now_us, uint64_t window_bytes, uint64_t resend_us, uint32_t* resent,
                       uint32_t* next_seq = nullptr);
  // 收到一块。seq = 数据头里带回的请求序号（0 = 不知道）。offset 要对齐、长度要对；重复 / 已经读过 / 没要过的返回 false
  bool OnData(uint64_t offset, const uint8_t* d, size_t n, uint32_t seq = 0);
  // 从读位置拷出连续到了的数据（最多 n 字节），推进读位置
  size_t Take(uint8_t* dst, size_t n);
  void Seek(uint64_t pos);
  uint64_t pos() const { return pos_; }
  uint64_t size() const { return size_; }
  bool eof() const { return pos_ >= size_; }
  size_t buffered_chunks() const { return have_.size(); }
  size_t asked_chunks() const { return asked_.size(); }

 private:
  uint64_t ChunkLen(uint64_t i) const;
  uint64_t size_, chunks_;
  uint64_t pos_ = 0, next_ = 0;
  std::map<uint64_t, std::vector<uint8_t>> have_;
  struct Ask {
    uint64_t t;    // 上次要的时间
    uint32_t seq;  // 上次是哪个请求要的
  };
  std::map<uint64_t, Ask> asked_;  // 块号 → 上次怎么要的
  // 快速重要：已经到了的数据里请求序号最大的那个（和该请求里最靠后的块号）。源按请求顺序发，
  // 比它早的请求里还没到的块、或同一请求里靠前 3 块以上还没到的，基本就是丢了，不用等超时
  bool arr_any_ = false;
  uint32_t arr_seq_ = 0;
  uint64_t arr_idx_ = 0;
};

// 文件数据的限速：收方定，写在每个请求里告诉源。每 200 ms 看一次这段时间要了多少块、重要了多少块：
// 丢得多（> 15%）砍到 70%；丢得少（< 6%）且确实在等数据就加 1/8；中间不动。随机丢包（Wi-Fi）不至于把速度压到底。
// 「丢」包括请求包丢了（一个请求最多 60 块一起没了），所以阈值比单纯数据丢包率高一些
class RateCtl {
 public:
  static constexpr uint32_t kStartKbps = 16'000, kMinKbps = 1'000, kMaxKbps = 200'000;
  void OnSent(uint32_t chunks) { sent_ += chunks; }
  void OnLoss(uint32_t chunks) { lost_ += chunks; }
  void Tick(uint64_t now_us, bool busy);  // 驱动线程每 5 ms 调；busy = 这段时间确实在等数据
  // 线路排队延迟（测量方法：往返比底数高出多少）。≥ 25 ms 不再加速，≥ 50 ms 降到 70%（半秒最多一次）：
  // 线路只排队不丢包时（路由器缓冲深）光看丢包会一直加，把画面和鼠标的延迟顶上去
  void SetQueue(uint32_t queue_us, uint64_t now_us) { queue_us_ = queue_us; queue_at_ = now_us; }
  uint32_t kbps() const { return kbps_; }
  // 窗口（在途 + 已到未读）：约 120 ms 的量，至少 64 KB
  uint64_t window_bytes() const;
  // 一块多久没到算丢：窗口排队时间的 2 倍 + 300 ms
  uint64_t resend_us() const;

 private:
  uint32_t kbps_ = kStartKbps;
  uint64_t last_tick_ = 0;
  uint32_t sent_ = 0, lost_ = 0;
  bool busy_ = false;
  uint32_t queue_us_ = 0;
  uint64_t queue_at_ = 0, last_queue_cut_ = 0;
};

// 源发文件数据的节拍器：按 kbps 放行，超了就睡
class Pacer {
 public:
  void Wait(size_t bytes, uint32_t kbps);

 private:
  uint64_t next_us_ = 0;
};

class FileService {
 public:
  using SendFn = std::function<void(wire::MsgType, const std::vector<uint8_t>&)>;
  FileService(SendFn send, std::string who);
  ~FileService();
  FileService(const FileService&) = delete;
  FileService& operator=(const FileService&) = delete;

  // 收包线程调用：是文件传输的包就处理并返回 true（只给已认证的对方的包）
  bool HandlePacket(wire::MsgType t, const uint8_t* body, size_t len);
  // 连上 / 断开；peer_files = 对方会传文件
  void SetPeer(bool connected, bool peer_files);
  bool peer_files() const { return peer_files_; }
  // 线路排队延迟（微秒），任意线程；文件数据据此让路
  void SetLinkQueue(uint32_t queue_us);

  // ---- 源 ----
  // 把本机这些文件 / 文件夹作为一份清单发给对方。返回清单号（0 = 失败，err 是给人看的一句话）
  uint32_t Offer(const std::vector<std::wstring>& paths, wire::FilePurpose p, uint16_t x, uint16_t y, std::wstring* err);
  // 对方报这份清单（拖放）收好了 / 失败了（网络线程里调，回调里别弹窗）
  std::function<void(uint32_t list_id, bool ok, wire::FileFail why, uint64_t bytes, uint32_t files)> on_peer_result;

  // ---- 收方 ----
  // 收到对方复制的文件清单（剪贴板）
  std::function<void(std::shared_ptr<const FileList>)> on_clipboard_list;
  // 收到对方「拖出来」的文件清单：控制端据此在本机开始拖放；没设就交给 on_clipboard_list
  std::function<void(std::shared_ptr<const FileList>)> on_drag_list;
  // 收到对方拖过来的文件：返回放到哪个文件夹（被控端按落点找；空 = 不收）
  std::function<std::wstring(const FileList&, std::wstring* where)> drop_folder;

  class Reader {
   public:
    // 阻塞读 offset 处最多 n 字节：>0 读到的字节，0 = 到头，-1 = 失败（stall_ms 内一点进展都没有、对方报错、断开）
    int64_t Read(uint64_t offset, void* buf, uint32_t n, uint32_t stall_ms);
    // 从头到尾顺序读完以后调：向源要校验值比对。没顺序读完（中间跳过）返回 true 但不算校验过
    bool Verify(uint32_t timeout_ms);
    uint64_t size() const { return size_; }
    wire::FileFail error() const { return err_; }
    ~Reader();

   private:
    friend class FileService;
    FileService* svc_ = nullptr;
    uint32_t list_ = 0, idx_ = 0;
    uint64_t size_ = 0;
    // 以下由 svc_->mu_ 保护
    ChunkFetcher fetch_{0};
    wire::FileFail err_ = wire::FileFail::None;
    bool wanted_ = false;          // 有人在读（驱动线程只给它发请求）
    uint64_t last_data_us_ = 0;
    bool hash_ok_seq_ = true;      // 一直是顺序读的，可以边读边算校验
    uint64_t hashed_ = 0;
    std::vector<uint8_t> hash_ctx_;  // crypto_blake2b_ctx
    bool remote_hash_ = false;
    uint8_t remote_hash_v_[32]{};
    uint64_t remote_size_ = 0;
    uint32_t hash_req_id_ = 0;
    uint64_t hash_asked_us_ = 0;
  };
  std::shared_ptr<Reader> OpenReader(uint32_t list_id, uint32_t idx);

  // 收方：一份清单里读到的字节数（给资源管理器粘贴算进度）。全部文件都读完并校验后会告诉源「完成」
  void NoteFileDone(uint32_t list_id, uint32_t idx, bool ok, wire::FileFail why);

  // 界面上显示的进度（最近 4 秒有动静的那一份）
  struct Progress {
    bool show = false;
    bool outgoing = false;  // true = 我这边的文件正传给对方
    bool finished = false, failed = false;
    uint32_t files = 0;
    uint64_t done = 0, total = 0;
    double bytes_per_s = 0;
    std::wstring where;  // 拖放：放到了对方哪里（对方告诉的不知道，就空）
    bool canceled = false;    // 这边取消了
    bool can_cancel = false;  // 正在传给对方，可以点「取消」
    uint32_t list_id = 0;     // 哪份清单（界面判断「新的一次传输」、诊断进度倒退用）
  };
  Progress progress();
  // 取消我这边正在传给对方的文件（拖放、对方正在粘贴的）。返回取消了几份
  int CancelOutgoing();
  struct Counters {
    uint64_t data_sent = 0, data_recv = 0, reqs_sent = 0, resent_chunks = 0, reqs_served = 0;
  };
  Counters counters();

 private:
  struct OutList {
    std::shared_ptr<FileList> list;
    std::vector<std::wstring> local;
    uint64_t created_us = 0;
    uint64_t peer_bytes = 0, last_peer_us = 0;
    double rate = 0;
    uint64_t rate_bytes = 0, rate_us = 0;
    int state = 0;  // 0 进行中 / 1 完成 / 2 失败
    bool canceled = false;  // 这边点了「取消」：之后对方要数据一律回 Gone，对方报的结果不再弹窗
    uint64_t state_us = 0;
  };
  struct InList {
    std::shared_ptr<FileList> list;
    uint64_t got = 0;               // 读到的字节（可能多于 total：粘贴了两次）
    uint64_t last_progress_sent = 0, last_progress_us = 0, last_got_us = 0;
    std::vector<uint8_t> file_done;  // 这一轮每个文件读完并校验了没有
    uint32_t done_n = 0;
    double rate = 0;
    uint64_t rate_bytes = 0, rate_us = 0;
    int state = 0;
    uint64_t state_us = 0;
    std::wstring where;
  };

  void OnListDone(wire::ClipFormat f, std::vector<uint8_t> data);
  void OnReq(const wire::FileReqMsg& r);
  void OnData(const wire::FileDataHdr& h, const uint8_t* d, size_t n);
  void OnStatus(const wire::FileStatusMsg& s);
  void DriverMain();
  void SourceMain();
  void DownloadMain(std::shared_ptr<FileList> l, std::wstring folder);
  void SendStatus(uint32_t list, uint32_t idx, wire::FileCode c, uint64_t v, const uint8_t* hash = nullptr);
  void SendBody(wire::MsgType t, const void* p, size_t n);

  SendFn send_;
  std::string who_;
  ClipTransfer list_xfer_;
  std::atomic<bool> quit_{false};
  std::atomic<bool> connected_{false}, peer_files_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  std::map<uint32_t, OutList> out_;   // 我发出去的清单
  std::map<uint32_t, InList> in_;     // 对方发来的清单
  std::map<uint64_t, std::weak_ptr<Reader>> readers_;
  std::map<uint32_t, std::wstring> where_of_;  // 我发出的拖放清单，对方说放在了哪
  RateCtl rate_;
  uint32_t next_list_ = 0, next_req_ = 1;
  // 源的请求队列（源线程按顺序读盘、限速发出）
  std::deque<wire::FileReqMsg> reqs_;
  Counters cnt_;
  struct FinalRepeat {  // 收方的最终结果（完成 / 失败）补发几次
    wire::FileStatusMsg msg;
    uint64_t next_us, gap_us;
    int left;
  };
  std::vector<FinalRepeat> finals_;
  std::vector<std::thread> downloads_;
  std::thread driver_, source_;
};

}  // namespace rc
