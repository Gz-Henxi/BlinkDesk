// 剪贴板同步。
// ClipTransfer：在 UDP 上可靠地传一段内容（分块 + 每块确认 + 超时重发），不碰 Windows 剪贴板，单元测试直接测它。
// ClipboardSync：自己一个线程 + 隐藏窗口，监听本机剪贴板变化 → 读出文字 / 图片 → 用 ClipTransfer 发给对方；
// 收到对方的内容 → 写进本机剪贴板（并防止「写进去又被当成新复制发回去」）。
#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "protocol/rc_wire.h"

namespace rc {

class ClipTransfer {
 public:
  using SendFn = std::function<void(wire::MsgType, const std::vector<uint8_t>& body)>;
  using DoneFn = std::function<void(wire::ClipFormat, std::vector<uint8_t>)>;
  // 文件清单也用这套可靠分块，换一对消息类型、换一张「格式 → 上限」表就行
  struct Channel {
    wire::MsgType chunk = wire::MsgType::ClipChunk, ack = wire::MsgType::ClipAck;
    std::function<size_t(wire::ClipFormat)> limit;  // 某种格式最多多少字节；0 = 不收。空 = 剪贴板默认（文字 4 MB、图片 32 MB）
  };
  ClipTransfer(SendFn send, DoneFn done, Channel ch = {});

  void Offer(wire::ClipFormat format, std::vector<uint8_t> data, uint64_t now_us);  // 开始发送（顶掉还没发完的）
  void OnChunk(const uint8_t* body, size_t len, uint64_t now_us);
  void OnAck(const uint8_t* body, size_t len, uint64_t now_us);
  void Tick(uint64_t now_us);  // 每 20~50 ms 调一次：超时重发、放弃

  struct Stats {
    uint32_t chunks_sent = 0, chunks_resent = 0, sends_done = 0, sends_failed = 0, receives_done = 0;
  };
  Stats stats() const;
  bool sending() const;

 private:
  void Pump(uint64_t now);  // 持锁调用：窗口内补发新块
  void SendChunk(size_t i, uint64_t now, bool resend);

  SendFn send_;
  DoneFn done_;
  Channel ch_;
  mutable std::mutex mu_;
  // 发送方
  uint32_t out_id_ = 0;
  wire::ClipFormat out_fmt_ = wire::ClipFormat::Text;
  std::vector<uint8_t> out_;
  std::vector<uint8_t> out_acked_;
  std::vector<uint64_t> out_sent_at_;
  size_t out_next_ = 0, out_acked_n_ = 0, out_count_ = 0;
  uint64_t out_progress_us_ = 0;
  bool out_active_ = false;
  // 接收方
  uint32_t in_id_ = 0;
  bool in_done_ = false;
  uint64_t in_last_us_ = 0;
  wire::ClipFormat in_fmt_ = wire::ClipFormat::Text;
  std::vector<uint8_t> in_;
  std::vector<uint8_t> in_have_;
  size_t in_have_n_ = 0;
  Stats stats_;
};

class ClipboardSync {
 public:
  // who：日志里的称呼（"被控端" / "控制端"）
  ClipboardSync(ClipTransfer::SendFn send, std::string who);
  ~ClipboardSync();
  ClipboardSync(const ClipboardSync&) = delete;
  ClipboardSync& operator=(const ClipboardSync&) = delete;

  // 收包线程调用：是剪贴板的包就处理并返回 true
  bool HandlePacket(wire::MsgType t, const uint8_t* body, size_t len);
  // 把本机当前剪贴板发给对方（控制端连上时调用，这样连之前复制的东西也能直接粘到对面）
  void PushCurrent();
  // 对方在不在、要不要剪贴板：不要的时候本机复制什么都不读不发（被控端没人连时就是这样）
  void SetActive(bool on) { active_ = on; }
  // 用户在资源管理器里复制了文件 / 文件夹（CF_HDROP），交给文件传输发清单。在剪贴板线程里调
  std::function<void(std::vector<std::wstring>)> on_copy_files;

 private:
  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp);
  void ThreadMain();
  void ReadAndSend(bool force);
  void Apply(wire::ClipFormat fmt, const std::vector<uint8_t>& data);
  void OnReceived(wire::ClipFormat fmt, std::vector<uint8_t> data);

  std::string who_;
  ClipTransfer xfer_;
  std::thread thread_;
  std::atomic<HWND> hwnd_{nullptr};
  std::atomic<bool> active_{true};
  std::mutex pend_mu_;
  bool have_pending_ = false;
  wire::ClipFormat pend_fmt_ = wire::ClipFormat::Text;
  std::vector<uint8_t> pending_;  // 收齐、等窗口线程写进剪贴板的内容
  // 以下只在窗口线程里用
  DWORD own_seq_ = 0;     // 自己写剪贴板后的序号：再收到这个序号的变化通知不算「用户复制」
  size_t last_hash_ = 0;  // 最近一次发出 / 收到的内容，一样的不重复发
  size_t last_files_hash_ = 0;  // 文件：只挡 2 秒内同一批的重复通知（防回声靠标记格式）；过一会儿再复制同样的文件照样发
  uint64_t last_files_us_ = 0;
};

}  // namespace rc
