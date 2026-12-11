#include "common/file_transfer.h"

#include <objbase.h>

#include <algorithm>
#include <cstring>
#include <set>

#include "common/clock.h"
#include "common/log.h"
#include "third_party/monocypher/monocypher.h"

namespace rc {

namespace {

constexpr uint64_t kChunk = wire::kFileChunkPayload;
constexpr uint64_t kChunksPerReq = wire::kFileMaxReq / wire::kFileChunkPayload;  // 60
constexpr size_t kMaxLists = 16;

std::string U8(const std::wstring& w) { return log::Narrow(w); }

std::wstring W(const char* s, size_t n) {
  const int k = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, static_cast<int>(n), nullptr, 0);
  if (k <= 0) return {};
  std::wstring w(static_cast<size_t>(k), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, static_cast<int>(n), w.data(), k);
  return w;
}

std::wstring Lower(std::wstring s) {
  if (!s.empty()) CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
  return s;
}

std::wstring ParentOf(const std::wstring& p) {
  const size_t k = p.find_last_of(L'\\');
  return k == std::wstring::npos ? std::wstring() : p.substr(0, k);
}

std::wstring LastName(std::wstring p) {
  while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
  const size_t k = p.find_last_of(L"\\/");
  return k == std::wstring::npos ? p : p.substr(k + 1);
}

uint64_t Ft(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

const char* FailName(wire::FileFail f) {
  switch (f) {
    case wire::FileFail::None: return "无";
    case wire::FileFail::Network: return "网络断了或对方没响应";
    case wire::FileFail::ReadError: return "源文件读不了";
    case wire::FileFail::Changed: return "源文件复制后被改过";
    case wire::FileFail::HashMismatch: return "校验不一致";
    case wire::FileFail::WriteError: return "写不进去";
    case wire::FileFail::Gone: return "清单已失效";
    case wire::FileFail::Canceled: return "对方取消了";
  }
  return "?";
}

}  // namespace

// ================= 清单 =================

uint32_t FileList::file_count() const {
  uint32_t n = 0;
  for (auto& i : items)
    if (!i.dir()) ++n;
  return n;
}

std::vector<uint8_t> EncodeFileList(const FileList& l) {
  std::vector<uint8_t> out(sizeof(wire::FileListHdr));
  wire::FileListHdr h{};
  h.list_id = l.id;
  h.purpose = l.purpose;
  h.drop_x = l.drop_x;
  h.drop_y = l.drop_y;
  h.count = static_cast<uint32_t>(l.items.size());
  h.total_bytes = l.total;
  std::memcpy(out.data(), &h, sizeof(h));
  for (auto& it : l.items) {
    const std::string name = U8(it.name);
    wire::FileEntryHdr e{};
    e.size = it.size;
    e.mtime = it.mtime;
    e.attrs = it.attrs;
    e.name_len = static_cast<uint16_t>(name.size());
    const size_t at = out.size();
    out.resize(at + sizeof(e) + name.size());
    std::memcpy(out.data() + at, &e, sizeof(e));
    std::memcpy(out.data() + at + sizeof(e), name.data(), name.size());
  }
  return out;
}

bool DecodeFileList(const uint8_t* d, size_t n, FileList* out) {
  if (n < sizeof(wire::FileListHdr) || n > wire::kFileMaxListBytes) return false;
  wire::FileListHdr h;
  std::memcpy(&h, d, sizeof(h));
  if (h.count > wire::kFileMaxEntries) return false;
  if (h.purpose != wire::FilePurpose::Clipboard && h.purpose != wire::FilePurpose::Drop && h.purpose != wire::FilePurpose::DragOut)
    return false;
  FileList l;
  l.id = h.list_id;
  l.purpose = h.purpose;
  l.drop_x = h.drop_x;
  l.drop_y = h.drop_y;
  size_t at = sizeof(h);
  std::set<std::wstring> dirs, names;
  uint64_t total = 0;
  for (uint32_t i = 0; i < h.count; ++i) {
    if (n - at < sizeof(wire::FileEntryHdr)) return false;
    wire::FileEntryHdr e;
    std::memcpy(&e, d + at, sizeof(e));
    at += sizeof(e);
    if (e.name_len == 0 || n - at < e.name_len) return false;
    FileItem it;
    it.name = W(reinterpret_cast<const char*>(d + at), e.name_len);
    at += e.name_len;
    it.size = e.size;
    it.mtime = e.mtime;
    it.attrs = e.attrs;
    if (it.name.empty() || it.name.size() > wire::kFileMaxName || !SafeRelativePath(it.name)) return false;
    const std::wstring low = Lower(it.name);
    if (!names.insert(low).second) return false;  // 重名
    const std::wstring parent = ParentOf(low);
    if (!parent.empty() && !dirs.count(parent)) return false;  // 文件夹要排在里面的东西前面
    if (it.dir()) {
      if (it.size) return false;
      dirs.insert(low);
    } else {
      if (it.size > (1ull << 50) || total + it.size < total) return false;
      total += it.size;
    }
    l.items.push_back(std::move(it));
  }
  if (at != n || total != h.total_bytes) return false;
  l.total = total;
  *out = std::move(l);
  return true;
}

bool SafeRelativePath(const std::wstring& p) {
  if (p.empty() || p.size() > wire::kFileMaxName) return false;
  if (p.front() == L'\\') return false;
  size_t start = 0;
  while (start <= p.size()) {
    size_t end = p.find(L'\\', start);
    if (end == std::wstring::npos) end = p.size();
    const std::wstring c = p.substr(start, end - start);
    if (c.empty() || c == L"." || c == L"..") return false;
    for (wchar_t ch : c)
      if (ch < 32 || wcschr(L"<>:\"/|?*", ch)) return false;
    if (c.back() == L'.' || c.back() == L' ') return false;
    std::wstring stem = Lower(c.substr(0, c.find(L'.')));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    static const wchar_t* kReserved[] = {L"con", L"prn", L"aux", L"nul", L"conin$", L"conout$"};
    for (auto* r : kReserved)
      if (stem == r) return false;
    if (stem.size() == 4 && (stem.rfind(L"com", 0) == 0 || stem.rfind(L"lpt", 0) == 0) && stem[3] >= L'0' && stem[3] <= L'9')
      return false;
    start = end + 1;
    if (end == p.size()) break;
  }
  return true;
}

namespace {
struct Walker {
  FileList* out;
  std::vector<std::wstring>* local;
  std::wstring* err;
  bool Add(const std::wstring& path, const std::wstring& rel, const WIN32_FILE_ATTRIBUTE_DATA& a) {
    if (rel.size() > wire::kFileMaxName) {
      *err = L"有文件的路径太长，没法传：" + rel.substr(0, 40) + L"…";
      return false;
    }
    if (out->items.size() >= wire::kFileMaxEntries) {
      *err = L"一次最多传 20000 个文件 / 文件夹。";
      return false;
    }
    FileItem it;
    it.name = rel;
    it.attrs = a.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                                     FILE_ATTRIBUTE_ARCHIVE);
    it.mtime = Ft(a.ftLastWriteTime);
    if (!it.dir()) {
      it.size = (static_cast<uint64_t>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
      out->total += it.size;
    }
    out->items.push_back(std::move(it));
    local->push_back(path);
    return true;
  }
  bool Dir(const std::wstring& path, const std::wstring& rel) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW((path + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) return true;  // 空的或没权限：只建空文件夹
    bool ok = true;
    std::vector<std::pair<std::wstring, WIN32_FILE_ATTRIBUTE_DATA>> subdirs;
    do {
      const std::wstring nm = fd.cFileName;
      if (nm == L"." || nm == L"..") continue;
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        continue;  // 链接点 / 符号链接的文件夹：跳过，免得绕圈
      WIN32_FILE_ATTRIBUTE_DATA a{};
      a.dwFileAttributes = fd.dwFileAttributes;
      a.ftLastWriteTime = fd.ftLastWriteTime;
      a.nFileSizeHigh = fd.nFileSizeHigh;
      a.nFileSizeLow = fd.nFileSizeLow;
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        subdirs.push_back({nm, a});
      } else if (!Add(path + L"\\" + nm, rel + L"\\" + nm, a)) {
        ok = false;
        break;
      }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    for (size_t i = 0; ok && i < subdirs.size(); ++i) {
      const std::wstring p = path + L"\\" + subdirs[i].first, r = rel + L"\\" + subdirs[i].first;
      ok = Add(p, r, subdirs[i].second) && Dir(p, r);
    }
    return ok;
  }
};
}  // namespace

bool BuildFileList(const std::vector<std::wstring>& paths, FileList* out, std::vector<std::wstring>* local, std::wstring* err) {
  out->items.clear();
  out->total = 0;
  local->clear();
  if (paths.empty()) {
    *err = L"没有文件。";
    return false;
  }
  Walker w{out, local, err};
  std::set<std::wstring> tops;
  for (auto& raw : paths) {
    std::wstring p = raw;
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) {
      *err = L"找不到「" + LastName(p) + L"」，可能已被删除或移动。";
      return false;
    }
    const std::wstring name = LastName(p);
    if (name.empty() || name.find(L':') != std::wstring::npos) {
      *err = L"不能传整个磁盘，请选文件或文件夹。";
      return false;
    }
    if (!tops.insert(Lower(name)).second) {
      *err = L"有两个同名的「" + name + L"」，请分开传。";
      return false;
    }
    if (!w.Add(p, name, a)) return false;
    if ((a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !w.Dir(p, name)) return false;
  }
  return true;
}

std::wstring UniqueName(const std::wstring& folder, const std::wstring& name) {
  // 「名字.blinkdesk-part」在也算占用：同名的另一份还在传
  auto exists = [&](const std::wstring& n) {
    return GetFileAttributesW((folder + L"\\" + n).c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetFileAttributesW((folder + L"\\" + n + L".blinkdesk-part").c_str()) != INVALID_FILE_ATTRIBUTES;
  };
  if (!exists(name)) return name;
  const DWORD a = GetFileAttributesW((folder + L"\\" + name).c_str());
  size_t dot = (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? std::wstring::npos : name.find_last_of(L'.');
  if (dot == 0) dot = std::wstring::npos;
  const std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot);
  const std::wstring ext = dot == std::wstring::npos ? L"" : name.substr(dot);
  for (int i = 2; i < 10000; ++i) {
    std::wstring n = stem + L" (" + std::to_wstring(i) + L")" + ext;
    if (!exists(n)) return n;
  }
  return stem + L" (" + std::to_wstring(GetTickCount()) + L")" + ext;
}

std::wstring SizeText(uint64_t n) {
  wchar_t b[64];
  if (n < 1024) swprintf_s(b, L"%llu 字节", static_cast<unsigned long long>(n));
  else if (n < (1ull << 20)) swprintf_s(b, L"%.1f KB", n / 1024.0);
  else if (n < (1ull << 30)) swprintf_s(b, L"%.1f MB", n / 1048576.0);
  else swprintf_s(b, L"%.2f GB", n / 1073741824.0);
  return b;
}

// ================= ChunkFetcher =================

ChunkFetcher::ChunkFetcher(uint64_t size) : size_(size), chunks_((size + kChunk - 1) / kChunk) {}

uint64_t ChunkFetcher::ChunkLen(uint64_t i) const { return std::min<uint64_t>(kChunk, size_ - i * kChunk); }

std::vector<ChunkFetcher::Req> ChunkFetcher::Due(uint64_t now, uint64_t window, uint64_t resend_us, uint32_t* resent,
                                                 uint32_t* next_seq) {
  std::vector<Req> out;
  uint32_t local_seq = 1;
  uint32_t* seq_src = next_seq ? next_seq : &local_seq;
  // 一个请求一个递增序号；这个请求里的块登记上「什么时候、哪个序号要的」
  auto emit = [&](uint64_t first, uint64_t count) {
    const uint64_t off = first * kChunk;
    const uint32_t seq = (*seq_src)++;
    for (uint64_t k = first; k < first + count; ++k) asked_[k] = Ask{now, seq};
    out.push_back({off, static_cast<uint32_t>(std::min<uint64_t>(count * kChunk, size_ - off)), seq});
  };
  // 1) 丢了的重要（连续的合并）
  std::vector<uint64_t> lost;
  for (auto& [i, a] : asked_) {
    // 源按请求的先后顺序发：比已经到了的那块的请求早、或同一请求里靠前 3 块以上还没到 → 丢了，不用等超时
    const bool overtaken = arr_any_ && (a.seq < arr_seq_ || (a.seq == arr_seq_ && i + 3 < arr_idx_));
    if (overtaken || now - a.t >= resend_us) lost.push_back(i);
  }
  uint32_t re = 0;
  uint64_t run_first = 0, run_n = 0;
  for (uint64_t i : lost) {
    ++re;
    if (run_n && i == run_first + run_n && run_n < kChunksPerReq) {
      ++run_n;
    } else {
      if (run_n) emit(run_first, run_n);
      run_first = i;
      run_n = 1;
    }
  }
  if (run_n) emit(run_first, run_n);
  if (resent) *resent = re;
  // 2) 窗口内往后要新的
  const uint64_t rc = pos_ / kChunk;
  if (next_ < rc) next_ = rc;
  run_n = 0;
  while (next_ < chunks_ && (next_ - rc) * kChunk < window) {
    const uint64_t i = next_++;
    if (have_.count(i) || asked_.count(i)) continue;
    if (run_n && i == run_first + run_n && run_n < kChunksPerReq) {
      ++run_n;
    } else {
      if (run_n) emit(run_first, run_n);
      run_first = i;
      run_n = 1;
    }
  }
  if (run_n) emit(run_first, run_n);
  return out;
}

bool ChunkFetcher::OnData(uint64_t offset, const uint8_t* d, size_t n, uint32_t seq) {
  if (offset % kChunk || offset >= size_) return false;
  const uint64_t i = offset / kChunk;
  if (n != ChunkLen(i)) return false;
  if (i < pos_ / kChunk || have_.count(i)) return false;
  auto it = asked_.find(i);
  if (it == asked_.end()) return false;  // 没要过（seek 之前的旧请求）
  // seq 是这块数据回应的那个请求（可能是重要之前的旧请求晚到了），按它算「源已经发到哪了」
  if (seq && (!arr_any_ || seq > arr_seq_ || (seq == arr_seq_ && i > arr_idx_))) {
    arr_any_ = true;
    arr_seq_ = seq;
    arr_idx_ = i;
  }
  asked_.erase(it);
  have_[i].assign(d, d + n);
  return true;
}

size_t ChunkFetcher::Take(uint8_t* dst, size_t n) {
  size_t got = 0;
  while (got < n && pos_ < size_) {
    const uint64_t i = pos_ / kChunk;
    auto it = have_.find(i);
    if (it == have_.end()) break;
    const size_t in = static_cast<size_t>(pos_ - i * kChunk);
    const size_t k = std::min(n - got, it->second.size() - in);
    std::memcpy(dst + got, it->second.data() + in, k);
    got += k;
    pos_ += k;
    if (pos_ >= (i + 1) * kChunk || pos_ >= size_) have_.erase(it);
  }
  return got;
}

void ChunkFetcher::Seek(uint64_t pos) {
  if (pos == pos_) return;
  pos_ = std::min(pos, size_);
  const uint64_t rc = pos_ / kChunk;
  for (auto it = have_.begin(); it != have_.end();) it = it->first < rc ? have_.erase(it) : std::next(it);
  for (auto it = asked_.begin(); it != asked_.end();) it = it->first < rc ? asked_.erase(it) : std::next(it);
  next_ = rc;  // Due 会跳过已经有 / 已经要过的块
}

// ================= RateCtl / Pacer =================

void RateCtl::Tick(uint64_t now, bool busy) {
  busy_ = busy_ || busy;
  if (now - last_tick_ < 200'000) return;
  last_tick_ = now;
  const double frac = sent_ ? static_cast<double>(lost_) / sent_ : 0.0;
  const uint32_t queue = now - queue_at_ < 1'500'000 ? queue_us_ : 0;  // 1.5 秒没更新就不算
  if (queue >= 50'000) {
    if (now - last_queue_cut_ >= 500'000) {
      last_queue_cut_ = now;
      kbps_ = std::max(kMinKbps, static_cast<uint32_t>(kbps_ * 0.7));
    }
  } else if (sent_ >= 20 && frac > 0.15)
    kbps_ = std::max(kMinKbps, static_cast<uint32_t>(kbps_ * 0.7));
  else if (busy_ && frac < 0.06 && queue < 25'000)
    kbps_ = std::min(kMaxKbps, kbps_ + std::max<uint32_t>(1000, kbps_ / 8));
  sent_ = lost_ = 0;
  busy_ = false;
}

uint64_t RateCtl::window_bytes() const { return std::max<uint64_t>(64 * 1024, static_cast<uint64_t>(kbps_) * 15); }

uint64_t RateCtl::resend_us() const { return 300'000 + 2 * window_bytes() * 8000 / std::max<uint32_t>(kbps_, 1); }

void Pacer::Wait(size_t bytes, uint32_t kbps) {
  kbps = std::clamp(kbps, RateCtl::kMinKbps, RateCtl::kMaxKbps);
  uint64_t now = NowUs();
  // Sleep 的粒度约 15 ms（系统时钟）：睡过头的那段时间的额度要补上，不然实际速度只有设定的零头；
  // 但闲了超过 20 ms 就不攒（不然闲很久之后会一下子猛发）
  if (next_us_ + 20'000 < now) next_us_ = now;
  if (next_us_ > now + 2'000) {
    Sleep(static_cast<DWORD>((next_us_ - now) / 1000));
  }
  next_us_ += bytes * 8000 / kbps;
}

// ================= FileService =================

FileService::FileService(SendFn send, std::string who)
    : send_(std::move(send)),
      who_(std::move(who)),
      list_xfer_([this](wire::MsgType t, const std::vector<uint8_t>& b) { send_(t, b); },
                 [this](wire::ClipFormat f, std::vector<uint8_t> d) { OnListDone(f, std::move(d)); },
                 ClipTransfer::Channel{wire::MsgType::FileListChunk, wire::MsgType::FileListAck,
                                       [](wire::ClipFormat f) -> size_t {
                                         return f == wire::kClipFormatFiles ? wire::kFileMaxListBytes : 0;
                                       }}) {
  next_list_ = (static_cast<uint32_t>(GetTickCount()) & 0xFFFFu) << 12;  // 每次启动从不同的号开始，旧清单号不会撞上
  driver_ = std::thread([this] { DriverMain(); });
  source_ = std::thread([this] { SourceMain(); });
}

FileService::~FileService() {
  quit_ = true;
  {
    std::lock_guard lk(mu_);
    for (auto& [k, w] : readers_)
      if (auto r = w.lock()) r->err_ = wire::FileFail::Network;
  }
  cv_.notify_all();
  if (driver_.joinable()) driver_.join();
  if (source_.joinable()) source_.join();
  for (auto& t : downloads_)
    if (t.joinable()) t.join();
}

void FileService::SendBody(wire::MsgType t, const void* p, size_t n) {
  if (!connected_) return;
  std::vector<uint8_t> b(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
  send_(t, b);
}

void FileService::SendStatus(uint32_t list, uint32_t idx, wire::FileCode c, uint64_t v, const uint8_t* hash) {
  wire::FileStatusMsg s{};
  s.list_id = list;
  s.file_idx = idx;
  s.code = c;
  s.value = v;
  if (hash) std::memcpy(s.hash, hash, 32);
  SendBody(wire::MsgType::FileStatus, &s, sizeof(s));
}

bool FileService::HandlePacket(wire::MsgType t, const uint8_t* body, size_t len) {
  const uint64_t now = NowUs();
  switch (t) {
    case wire::MsgType::FileListChunk:
      list_xfer_.OnChunk(body, len, now);
      return true;
    case wire::MsgType::FileListAck:
      list_xfer_.OnAck(body, len, now);
      return true;
    case wire::MsgType::FileReq:
      if (len >= sizeof(wire::FileReqMsg)) {
        wire::FileReqMsg r;
        std::memcpy(&r, body, sizeof(r));
        OnReq(r);
      }
      return true;
    case wire::MsgType::FileData:
      if (len >= sizeof(wire::FileDataHdr)) {
        wire::FileDataHdr h;
        std::memcpy(&h, body, sizeof(h));
        OnData(h, body + sizeof(h), len - sizeof(h));
      }
      return true;
    case wire::MsgType::FileStatus:
      if (len >= sizeof(wire::FileStatusMsg)) {
        wire::FileStatusMsg s;
        std::memcpy(&s, body, sizeof(s));
        OnStatus(s);
      }
      return true;
    default:
      return false;
  }
}

void FileService::SetPeer(bool connected, bool peer_files) {
  const bool was = connected_.exchange(connected);
  peer_files_ = connected && peer_files;
  if (was && !connected) {
    std::lock_guard lk(mu_);
    for (auto& [k, w] : readers_)
      if (auto r = w.lock(); r && r->err_ == wire::FileFail::None) r->err_ = wire::FileFail::Network;
    reqs_.clear();
  }
  if (connected != was) log::Conn("文件传输：{}（{}，对方{}支持传文件）", connected ? "已连上" : "断开", who_, peer_files ? "" : "不");
  cv_.notify_all();
}

static const char* PurposeText(wire::FilePurpose p) {
  return p == wire::FilePurpose::Drop ? "拖放" : p == wire::FilePurpose::DragOut ? "拖出来" : "复制";
}

uint32_t FileService::Offer(const std::vector<std::wstring>& paths, wire::FilePurpose p, uint16_t x, uint16_t y,
                            std::wstring* err) {
  auto l = std::make_shared<FileList>();
  std::vector<std::wstring> local;
  if (!BuildFileList(paths, l.get(), &local, err)) {
    log::Conn("文件传输：清单没建成：{}", U8(*err));
    return 0;
  }
  l->purpose = p;
  l->drop_x = x;
  l->drop_y = y;
  std::vector<uint8_t> enc;
  {
    std::lock_guard lk(mu_);
    l->id = ++next_list_;
    enc = EncodeFileList(*l);
    if (enc.size() > wire::kFileMaxListBytes) {
      *err = L"文件太多了，请分几次传。";
      return 0;
    }
    while (out_.size() >= kMaxLists) out_.erase(out_.begin());  // 号是递增的，最前面的最旧
    OutList& o = out_[l->id];
    o.list = l;
    o.local = std::move(local);
    o.created_us = o.state_us = NowUs();
  }
  log::Conn("文件传输：发清单 #{}（{}）：{} 个文件、{} 个文件夹，共 {}", l->id, PurposeText(p),
            l->file_count(), l->items.size() - l->file_count(), U8(SizeText(l->total)));
  list_xfer_.Offer(wire::kClipFormatFiles, std::move(enc), NowUs());
  return l->id;
}

void FileService::OnListDone(wire::ClipFormat f, std::vector<uint8_t> data) {
  if (f != wire::kClipFormatFiles) return;
  auto l = std::make_shared<FileList>();
  if (!DecodeFileList(data.data(), data.size(), l.get())) {
    log::Warn("文件传输：收到的清单格式不对（{} 字节），不要", data.size());
    return;
  }
  {
    std::lock_guard lk(mu_);
    while (in_.size() >= kMaxLists) in_.erase(in_.begin());
    InList& in = in_[l->id];
    in.list = l;
    in.file_done.assign(l->items.size(), 0);
    in.last_got_us = NowUs();
  }
  log::Conn("文件传输：收到对方清单 #{}（{}）：{} 个文件，共 {}", l->id,
            PurposeText(l->purpose), l->file_count(), U8(SizeText(l->total)));
  if (l->purpose == wire::FilePurpose::DragOut) {  // 从对方拖出来的，交给拖放；没人接就当复制
    if (on_drag_list) on_drag_list(l);
    else if (on_clipboard_list) on_clipboard_list(l);
    return;
  }
  if (l->purpose == wire::FilePurpose::Clipboard) {
    if (on_clipboard_list) on_clipboard_list(l);
    return;
  }
  std::lock_guard lk(mu_);
  downloads_.emplace_back([this, l] { DownloadMain(l, {}); });
}

std::shared_ptr<FileService::Reader> FileService::OpenReader(uint32_t list_id, uint32_t idx) {
  std::lock_guard lk(mu_);
  auto it = in_.find(list_id);
  if (it == in_.end() || idx >= it->second.list->items.size() || it->second.list->items[idx].dir()) return nullptr;
  auto r = std::make_shared<Reader>();
  r->svc_ = this;
  r->list_ = list_id;
  r->idx_ = idx;
  r->size_ = it->second.list->items[idx].size;
  r->fetch_ = ChunkFetcher(r->size_);
  r->hash_ctx_.resize(sizeof(crypto_blake2b_ctx));
  crypto_blake2b_init(reinterpret_cast<crypto_blake2b_ctx*>(r->hash_ctx_.data()), 32);
  r->last_data_us_ = NowUs();
  readers_[(static_cast<uint64_t>(list_id) << 32) | idx] = r;
  return r;
}

FileService::Reader::~Reader() {
  if (!svc_) return;
  std::lock_guard lk(svc_->mu_);
  auto it = svc_->readers_.find((static_cast<uint64_t>(list_) << 32) | idx_);
  if (it != svc_->readers_.end() && it->second.expired()) svc_->readers_.erase(it);
}

int64_t FileService::Reader::Read(uint64_t offset, void* buf, uint32_t n, uint32_t stall_ms) {
  std::unique_lock lk(svc_->mu_);
  if (err_ != wire::FileFail::None) return -1;
  if (offset >= size_ || n == 0) return 0;
  if (offset != fetch_.pos()) {
    fetch_.Seek(offset);
    if (offset != hashed_) hash_ok_seq_ = false;
  }
  if (!wanted_) last_data_us_ = NowUs();
  wanted_ = true;
  while (true) {
    const size_t got = fetch_.Take(static_cast<uint8_t*>(buf), n);
    if (got) {
      if (hash_ok_seq_ && offset == hashed_) {
        crypto_blake2b_update(reinterpret_cast<crypto_blake2b_ctx*>(hash_ctx_.data()), static_cast<uint8_t*>(buf), got);
        hashed_ += got;
      }
      if (auto it = svc_->in_.find(list_); it != svc_->in_.end()) {
        it->second.got += got;
        it->second.last_got_us = NowUs();
      }
      return static_cast<int64_t>(got);
    }
    if (err_ != wire::FileFail::None) return -1;
    if (svc_->quit_ || !svc_->connected_) {
      err_ = wire::FileFail::Network;
      return -1;
    }
    if (NowUs() - last_data_us_ > static_cast<uint64_t>(stall_ms) * 1000) {
      err_ = wire::FileFail::Network;
      log::Conn("文件传输：清单 #{} 第 {} 个文件 {} 秒没收到数据，算失败", list_, idx_, stall_ms / 1000);
      return -1;
    }
    svc_->cv_.wait_for(lk, std::chrono::milliseconds(50));
  }
}

bool FileService::Reader::Verify(uint32_t timeout_ms) {
  std::unique_lock lk(svc_->mu_);
  if (err_ != wire::FileFail::None) return false;
  if (!hash_ok_seq_ || hashed_ != size_) {
    log::Conn("文件传输：清单 #{} 第 {} 个文件不是从头顺序读的，跳过校验", list_, idx_);
    return true;
  }
  uint8_t mine[32];
  {
    crypto_blake2b_ctx c;
    std::memcpy(&c, hash_ctx_.data(), sizeof(c));
    crypto_blake2b_final(&c, mine);
  }
  const uint64_t start = NowUs();
  hash_asked_us_ = 0;
  while (!remote_hash_) {
    if (err_ != wire::FileFail::None) return false;
    if (svc_->quit_ || !svc_->connected_) {
      err_ = wire::FileFail::Network;
      return false;
    }
    const uint64_t now = NowUs();
    if (now - start > static_cast<uint64_t>(timeout_ms) * 1000) {
      err_ = wire::FileFail::Network;
      log::Conn("文件传输：清单 #{} 第 {} 个文件等校验值超时", list_, idx_);
      return false;
    }
    if (!hash_asked_us_ || now - hash_asked_us_ > 2'000'000) {  // 丢了就再要
      hash_asked_us_ = now;
      wire::FileReqMsg q{};
      q.list_id = list_;
      q.file_idx = idx_;
      q.kind = wire::FileReqKind::Hash;
      q.req_id = hash_req_id_ = svc_->next_req_++;
      lk.unlock();
      svc_->SendBody(wire::MsgType::FileReq, &q, sizeof(q));
      lk.lock();
      continue;
    }
    svc_->cv_.wait_for(lk, std::chrono::milliseconds(50));
  }
  if (remote_size_ != size_ || std::memcmp(mine, remote_hash_v_, 32) != 0) {
    err_ = wire::FileFail::HashMismatch;
    log::Warn("文件传输：清单 #{} 第 {} 个文件校验不一致（对方 {} 字节）", list_, idx_, remote_size_);
    return false;
  }
  return true;
}

void FileService::NoteFileDone(uint32_t list_id, uint32_t idx, bool ok, wire::FileFail why) {
  bool send_done = false, send_fail = false;
  uint64_t total = 0;
  uint8_t where_kind = 0;
  {
    std::lock_guard lk(mu_);
    auto it = in_.find(list_id);
    if (it == in_.end()) return;
    InList& in = it->second;
    if (!ok) {
      if (in.state != 2) send_fail = true;
      in.state = 2;
      in.state_us = NowUs();
    } else if (idx < in.file_done.size() && !in.file_done[idx]) {
      in.file_done[idx] = 1;
      if (++in.done_n >= in.list->file_count()) {
        send_done = true;
        total = in.list->total;
        in.state = 1;
        in.state_us = NowUs();
        in.file_done.assign(in.file_done.size(), 0);  // 再粘贴一次就重新算
        in.done_n = 0;
        where_kind = in.where.find(L"桌面") != std::wstring::npos ? 1 : (in.where.empty() ? 0 : 2);
      }
    }
  }
  if (!send_fail && !send_done) return;
  wire::FileStatusMsg s{};
  s.list_id = list_id;
  s.file_idx = wire::kFileWholeList;
  if (send_fail) {
    log::Conn("文件传输：清单 #{} 失败：{}", list_id, FailName(why));
    s.code = wire::FileCode::Failed;
    s.value = static_cast<uint64_t>(why);
  } else {
    log::Conn("文件传输：清单 #{} 全部收好（{}），校验通过", list_id, U8(SizeText(total)));
    s.code = wire::FileCode::Done;
    s.value = total;
    s.reserved[0] = where_kind;  // 1 = 放在桌面，2 = 放在鼠标所在的文件夹
  }
  SendBody(wire::MsgType::FileStatus, &s, sizeof(s));
  // 最终结果只这一条，丢了源就一直不知道：0.3 / 0.6 / 1.2 秒后各再发一次（源 3 秒内的重复会忽略）
  std::lock_guard lk(mu_);
  finals_.push_back({s, NowUs() + 300'000, 300'000, 3});
}

void FileService::OnReq(const wire::FileReqMsg& r) {
  std::unique_lock lk(mu_);
  auto it = out_.find(r.list_id);
  if (it == out_.end() || it->second.canceled) {  // 取消了的也回 Gone：旧收方不认识 Canceled，靠这个停下
    lk.unlock();
    SendStatus(r.list_id, wire::kFileWholeList, wire::FileCode::Gone, 0);
    return;
  }
  const auto& items = it->second.list->items;
  if (r.file_idx >= items.size() || items[r.file_idx].dir()) return;
  if (r.kind == wire::FileReqKind::Data) {
    const uint64_t size = items[r.file_idx].size;
    if (r.offset % kChunk || r.offset >= size || r.length == 0 || r.length > wire::kFileMaxReq) return;
  } else if (r.kind != wire::FileReqKind::Hash) {
    return;
  }
  for (auto& q : reqs_)  // 重要的请求还在队里：不用再排一次
    if (q.list_id == r.list_id && q.file_idx == r.file_idx && q.offset == r.offset && q.length == r.length && q.kind == r.kind)
      return;
  if (reqs_.size() >= 1024) reqs_.pop_front();
  reqs_.push_back(r);
  cv_.notify_all();
}

void FileService::OnData(const wire::FileDataHdr& h, const uint8_t* d, size_t n) {
  std::lock_guard lk(mu_);
  auto it = readers_.find((static_cast<uint64_t>(h.list_id) << 32) | h.file_idx);
  if (it == readers_.end()) return;
  auto r = it->second.lock();
  if (!r) return;
  if (r->fetch_.OnData(h.offset, d, n, h.req_id)) {
    r->last_data_us_ = NowUs();
    cnt_.data_recv += n;
    cv_.notify_all();
  }
}

void FileService::OnStatus(const wire::FileStatusMsg& s) {
  std::function<void()> callback;
  {
    std::lock_guard lk(mu_);
    switch (s.code) {
      case wire::FileCode::HashOk:
      case wire::FileCode::ReadError:
      case wire::FileCode::Changed:
      case wire::FileCode::Gone:
      case wire::FileCode::Canceled: {
        for (auto& [k, w] : readers_) {
          auto r = w.lock();
          if (!r || r->list_ != s.list_id || (s.file_idx != wire::kFileWholeList && r->idx_ != s.file_idx)) continue;
          if (s.code == wire::FileCode::HashOk) {
            r->remote_hash_ = true;
            r->remote_size_ = s.value;
            std::memcpy(r->remote_hash_v_, s.hash, 32);
          } else if (r->err_ == wire::FileFail::None) {
            r->err_ = s.code == wire::FileCode::ReadError ? wire::FileFail::ReadError
                      : s.code == wire::FileCode::Changed  ? wire::FileFail::Changed
                      : s.code == wire::FileCode::Canceled ? wire::FileFail::Canceled
                                                           : wire::FileFail::Gone;
          }
        }
        cv_.notify_all();
        break;
      }
      case wire::FileCode::Progress:
      case wire::FileCode::Done:
      case wire::FileCode::Failed: {
        auto it = out_.find(s.list_id);
        if (it == out_.end()) break;
        OutList& o = it->second;
        if (o.canceled) break;  // 这边取消了：对方报的「失败」是意料之中，不弹窗
        const uint64_t now = NowUs();
        if (s.code == wire::FileCode::Progress) {
          o.peer_bytes = s.value;
          o.last_peer_us = now;
          if (o.state != 0 && now - o.state_us > 3'000'000) o.state = 0;  // 又粘贴了一次
          break;
        }
        const int st = s.code == wire::FileCode::Done ? 1 : 2;
        if (o.state == st && now - o.state_us < 3'000'000) break;  // 重复
        o.state = st;
        o.state_us = now;
        if (st == 1) o.peer_bytes = o.list->total;
        const bool ok = st == 1;
        const auto why = ok ? wire::FileFail::None : static_cast<wire::FileFail>(s.value);
        const uint64_t bytes = o.list->total;
        const uint32_t files = o.list->file_count();
        const uint32_t id = s.list_id;
        log::Conn("文件传输：对方报清单 #{} {}{}", id, ok ? "收好了" : "失败：", ok ? "" : FailName(why));
        if (on_peer_result) callback = [this, id, ok, why, bytes, files] { on_peer_result(id, ok, why, bytes, files); };
        // 对方说放在哪了（拖放）：记到进度里给界面显示
        if (ok) {
          static const wchar_t* kWhere[] = {L"", L"对方桌面", L"对方鼠标所在的文件夹"};
          where_of_[id] = s.reserved[0] < 3 ? kWhere[s.reserved[0]] : L"";
        }
        break;
      }
    }
  }
  if (callback) callback();
}

void FileService::SetLinkQueue(uint32_t queue_us) {
  std::lock_guard lk(mu_);
  rate_.SetQueue(queue_us, NowUs());
}

void FileService::DriverMain() {
  uint64_t last_list_tick = 0;
  std::vector<wire::FileReqMsg> out;
  std::vector<std::pair<uint32_t, uint64_t>> progress;
  std::vector<wire::FileStatusMsg> finals;
  while (!quit_) {
    Sleep(5);
    const uint64_t now = NowUs();
    if (now - last_list_tick >= 50'000) {
      last_list_tick = now;
      list_xfer_.Tick(now);
    }
    out.clear();
    progress.clear();
    finals.clear();
    {
      std::lock_guard lk(mu_);
      for (auto it = finals_.begin(); it != finals_.end();) {
        if (now < it->next_us) {
          ++it;
          continue;
        }
        finals.push_back(it->msg);
        it->gap_us *= 2;
        it->next_us = now + it->gap_us;
        it = --it->left > 0 ? std::next(it) : finals_.erase(it);
      }
      bool busy = false;
      if (connected_) {
        for (auto& [k, w] : readers_) {
          auto r = w.lock();
          if (!r || !r->wanted_ || r->err_ != wire::FileFail::None || r->fetch_.eof()) continue;
          uint32_t resent = 0;
          auto due = r->fetch_.Due(now, rate_.window_bytes(), rate_.resend_us(), &resent, &next_req_);
          if (resent) {
            rate_.OnLoss(resent);
            cnt_.resent_chunks += resent;
          }
          busy = true;
          for (auto& q : due) {
            rate_.OnSent(static_cast<uint32_t>((q.length + kChunk - 1) / kChunk));
            wire::FileReqMsg m{};
            m.list_id = r->list_;
            m.file_idx = r->idx_;
            m.offset = q.offset;
            m.length = q.length;
            m.req_id = q.seq;
            m.rate_kbps = rate_.kbps();
            m.kind = wire::FileReqKind::Data;
            out.push_back(m);
          }
        }
        for (auto& [id, in] : in_) {
          if (in.got != in.last_progress_sent && now - in.last_progress_us >= 500'000) {
            in.last_progress_sent = in.got;
            in.last_progress_us = now;
            progress.push_back({id, std::min(in.got, in.list->total)});
          }
        }
      }
      rate_.Tick(now, busy);
      cnt_.reqs_sent += out.size();
    }
    for (auto& m : out) SendBody(wire::MsgType::FileReq, &m, sizeof(m));
    for (auto& [id, v] : progress) SendStatus(id, wire::kFileWholeList, wire::FileCode::Progress, v);
    for (auto& s : finals) SendBody(wire::MsgType::FileStatus, &s, sizeof(s));
  }
}

void FileService::SourceMain() {
  HANDLE f = INVALID_HANDLE_VALUE;
  uint32_t f_list = 0, f_idx = 0;
  uint64_t f_used = 0;
  bool f_bad = false;
  wire::FileCode f_err = wire::FileCode::ReadError;
  Pacer pacer;
  std::vector<uint8_t> buf(wire::kFileMaxReq), pkt(sizeof(wire::FileDataHdr) + kChunk);
  auto close_file = [&] {
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    f = INVALID_HANDLE_VALUE;
    f_list = f_idx = 0;
    f_bad = false;
  };
  while (!quit_) {
    wire::FileReqMsg r{};
    std::wstring path;
    FileItem item;
    {
      std::unique_lock lk(mu_);
      cv_.wait_for(lk, std::chrono::milliseconds(500), [&] { return quit_ || !reqs_.empty(); });
      if (quit_) break;
      if (reqs_.empty()) {
        if (f != INVALID_HANDLE_VALUE && NowUs() - f_used > 10'000'000) close_file();  // 10 秒没人要：关掉，别占着文件
        continue;
      }
      r = reqs_.front();
      reqs_.pop_front();
      auto it = out_.find(r.list_id);
      if (it == out_.end() || it->second.canceled || r.file_idx >= it->second.list->items.size()) continue;
      path = it->second.local[r.file_idx];
      item = it->second.list->items[r.file_idx];
    }
    f_used = NowUs();
    if (f == INVALID_HANDLE_VALUE || f_list != r.list_id || f_idx != r.file_idx) {
      close_file();
      f_list = r.list_id;
      f_idx = r.file_idx;
      f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                      OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
      if (f == INVALID_HANDLE_VALUE) {
        f_bad = true;
        f_err = wire::FileCode::ReadError;
        log::Conn("文件传输：打不开「{}」（错误 {}）", U8(path), GetLastError());
      } else {
        BY_HANDLE_FILE_INFORMATION bi{};
        GetFileInformationByHandle(f, &bi);
        const uint64_t size = (static_cast<uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
        if (size != item.size || Ft(bi.ftLastWriteTime) != item.mtime) {
          f_bad = true;
          f_err = wire::FileCode::Changed;
          log::Conn("文件传输：「{}」复制之后被改过（大小 {} → {}）", U8(path), item.size, size);
        }
      }
    }
    if (f_bad) {
      SendStatus(r.list_id, r.file_idx, f_err, 0);
      continue;
    }
    if (r.kind == wire::FileReqKind::Hash) {
      crypto_blake2b_ctx c;
      crypto_blake2b_init(&c, 32);
      std::vector<uint8_t> big(1 << 20);
      LARGE_INTEGER z{};
      SetFilePointerEx(f, z, nullptr, FILE_BEGIN);
      uint64_t total = 0;
      bool ok = true;
      while (!quit_) {
        DWORD got = 0;
        if (!ReadFile(f, big.data(), static_cast<DWORD>(big.size()), &got, nullptr)) {
          ok = false;
          break;
        }
        if (!got) break;
        crypto_blake2b_update(&c, big.data(), got);
        total += got;
      }
      uint8_t h[32];
      crypto_blake2b_final(&c, h);
      if (!ok || total != item.size)
        SendStatus(r.list_id, r.file_idx, ok ? wire::FileCode::Changed : wire::FileCode::ReadError, 0);
      else
        SendStatus(r.list_id, r.file_idx, wire::FileCode::HashOk, total, h);
      continue;
    }
    const uint32_t len = static_cast<uint32_t>(std::min<uint64_t>(r.length, item.size - r.offset));
    LARGE_INTEGER off;
    off.QuadPart = static_cast<LONGLONG>(r.offset);
    DWORD got = 0;
    if (!SetFilePointerEx(f, off, nullptr, FILE_BEGIN) || !ReadFile(f, buf.data(), len, &got, nullptr) || got != len) {
      log::Conn("文件传输：读「{}」失败（错误 {}）", U8(path), GetLastError());
      f_bad = true;
      f_err = wire::FileCode::ReadError;
      SendStatus(r.list_id, r.file_idx, f_err, 0);
      continue;
    }
    for (uint32_t at = 0; at < len && !quit_ && connected_; at += static_cast<uint32_t>(kChunk)) {
      const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(kChunk), len - at);
      wire::FileDataHdr h{r.list_id, r.file_idx, r.offset + at, r.req_id};
      std::memcpy(pkt.data(), &h, sizeof(h));
      std::memcpy(pkt.data() + sizeof(h), buf.data() + at, n);
      pacer.Wait(n + 60, r.rate_kbps);
      SendBody(wire::MsgType::FileData, pkt.data(), sizeof(h) + n);
    }
    std::lock_guard lk(mu_);
    cnt_.reqs_served++;
    cnt_.data_sent += len;
  }
  close_file();
}

void FileService::DownloadMain(std::shared_ptr<FileList> l, std::wstring folder) {
  std::wstring where;
  if (folder.empty() && drop_folder) {
    // 找落点要用 COM（Shell、UI 自动化），放在一个用完就退的 MTA 线程里。
    // 以前整个下载线程是 STA 又不收消息，资源管理器之类往所有窗口广播消息时可能被它拖住
    std::thread([&] {
      const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      folder = drop_folder(*l, &where);
      if (SUCCEEDED(co)) CoUninitialize();
    }).join();
  }
  if (folder.empty()) {
    log::Conn("文件传输：没找到能放文件的地方，清单 #{} 不收", l->id);
    NoteFileDone(l->id, 0, false, wire::FileFail::WriteError);
    return;
  }
  {
    std::lock_guard lk(mu_);
    if (auto it = in_.find(l->id); it != in_.end()) it->second.where = where;
  }
  log::Conn("文件传输：清单 #{} 放到「{}」（{}）", l->id, U8(folder), U8(where));
  // 最上层的名字撞了就改名（a (2).txt），里面的东西跟着进新名字的文件夹
  std::map<std::wstring, std::wstring> top_map;
  auto target = [&](const std::wstring& rel) {
    const size_t k = rel.find(L'\\');
    const std::wstring top = k == std::wstring::npos ? rel : rel.substr(0, k);
    auto it = top_map.find(Lower(top));
    if (it == top_map.end()) it = top_map.emplace(Lower(top), UniqueName(folder, top)).first;
    return folder + L"\\" + it->second + (k == std::wstring::npos ? L"" : rel.substr(k));
  };
  std::vector<uint8_t> buf(256 * 1024);
  wire::FileFail fail = wire::FileFail::None;
  uint32_t files_done = 0;
  for (uint32_t i = 0; i < l->items.size() && fail == wire::FileFail::None && !quit_; ++i) {
    const FileItem& it = l->items[i];
    const std::wstring full = target(it.name);
    if (it.dir()) {
      if (!CreateDirectoryW(full.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) fail = wire::FileFail::WriteError;
      continue;
    }
    const std::wstring part = full + L".blinkdesk-part";
    HANDLE out = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
      log::Conn("文件传输：建不了「{}」（错误 {}）", U8(part), GetLastError());
      fail = wire::FileFail::WriteError;
      break;
    }
    auto rd = OpenReader(l->id, i);
    uint64_t pos = 0;
    while (rd && pos < it.size) {
      const int64_t n = rd->Read(pos, buf.data(), static_cast<uint32_t>(buf.size()), 30'000);
      if (n <= 0) break;
      DWORD w = 0;
      if (!WriteFile(out, buf.data(), static_cast<DWORD>(n), &w, nullptr) || w != n) {
        fail = wire::FileFail::WriteError;
        break;
      }
      pos += static_cast<uint64_t>(n);
    }
    if (fail == wire::FileFail::None && (!rd || pos != it.size))
      fail = rd && rd->error() != wire::FileFail::None ? rd->error() : wire::FileFail::Network;
    if (fail == wire::FileFail::None && !rd->Verify(static_cast<uint32_t>(15'000 + it.size / 50'000)))
      fail = rd->error() != wire::FileFail::None ? rd->error() : wire::FileFail::HashMismatch;
    if (fail == wire::FileFail::None) {
      FILETIME ft{static_cast<DWORD>(it.mtime), static_cast<DWORD>(it.mtime >> 32)};
      SetFileTime(out, nullptr, nullptr, &ft);
    }
    CloseHandle(out);
    rd.reset();
    if (fail != wire::FileFail::None || !MoveFileExW(part.c_str(), full.c_str(), 0)) {
      if (fail == wire::FileFail::None) fail = wire::FileFail::WriteError;
      DeleteFileW(part.c_str());
      break;
    }
    ++files_done;
    NoteFileDone(l->id, i, true, wire::FileFail::None);
  }
  if (fail != wire::FileFail::None) {
    log::Conn("文件传输：清单 #{} 收到第 {} 个文件时失败：{}", l->id, files_done + 1, FailName(fail));
    NoteFileDone(l->id, 0, false, fail);
  } else if (l->file_count() == 0) {
    NoteFileDone(l->id, 0, true, wire::FileFail::None);  // 只有空文件夹
    std::lock_guard lk(mu_);
    if (auto it = in_.find(l->id); it != in_.end()) it->second.state = 1;
  }
}

FileService::Progress FileService::progress() {
  std::lock_guard lk(mu_);
  const uint64_t now = NowUs();
  Progress p;
  uint64_t best = 0;
  for (auto& [id, o] : out_) {
    // 拖放的清单一发出去就显示（0%），不等对方第一次报进度——以前这段时间里会先显示上一次的结果（满格），再掉回 0，像在乱跳
    const bool just_dropped =
        o.state == 0 && !o.last_peer_us && o.list->purpose == wire::FilePurpose::Drop && now - o.created_us < 15'000'000;
    const uint64_t t = just_dropped ? o.created_us : std::max(o.last_peer_us, o.state != 0 ? o.state_us : 0);
    if (!t || t <= best) continue;
    const bool fresh = just_dropped || (o.state == 0 ? now - o.last_peer_us < 3'000'000 : now - o.state_us < 4'000'000);
    if (!fresh) continue;
    best = t;
    if (o.rate_us && now - o.rate_us >= 500'000) {
      o.rate = (o.peer_bytes - std::min(o.peer_bytes, o.rate_bytes)) * 1e6 / static_cast<double>(now - o.rate_us);
      o.rate_bytes = o.peer_bytes;
      o.rate_us = now;
    } else if (!o.rate_us) {
      o.rate_us = now;
      o.rate_bytes = o.peer_bytes;
    }
    p = {};
    p.show = true;
    p.outgoing = true;
    p.finished = o.state == 1;
    p.failed = o.state == 2;
    p.files = o.list->file_count();
    p.total = o.list->total;
    p.done = std::min(o.peer_bytes, o.list->total);
    p.bytes_per_s = o.rate;
    if (auto w = where_of_.find(id); w != where_of_.end()) p.where = w->second;
    p.canceled = o.canceled;
    p.can_cancel = o.state == 0;
    p.list_id = id;
  }
  for (auto& [id, in] : in_) {
    const uint64_t t = std::max(in.got ? in.last_got_us : 0, in.state != 0 ? in.state_us : 0);
    if (!t || t <= best) continue;
    const bool fresh = in.state == 0 ? now - in.last_got_us < 3'000'000 : now - in.state_us < 4'000'000;
    if (!fresh) continue;
    best = t;
    if (in.rate_us == 0 || now - in.rate_us >= 500'000) {
      if (in.rate_us) in.rate = (in.got - std::min(in.got, in.rate_bytes)) * 1e6 / static_cast<double>(now - in.rate_us);
      in.rate_bytes = in.got;
      in.rate_us = now;
    }
    p = {};
    p.show = true;
    p.outgoing = false;
    p.finished = in.state == 1;
    p.failed = in.state == 2;
    p.files = in.list->file_count();
    p.total = in.list->total;
    p.done = in.state == 1 ? in.list->total : std::min(in.got, in.list->total);
    p.bytes_per_s = in.rate;
    p.where = in.where;
    p.list_id = id;
  }
  return p;
}

int FileService::CancelOutgoing() {
  std::vector<uint32_t> ids;
  {
    std::lock_guard lk(mu_);
    const uint64_t now = NowUs();
    for (auto& [id, o] : out_) {
      if (o.state != 0 || o.canceled) continue;
      // 拖放：没完成就算在传；复制粘贴：对方最近 3 秒在读才算（没人粘贴的清单留着，以后还能粘贴）
      const bool active = o.list->purpose == wire::FilePurpose::Drop || (o.last_peer_us && now - o.last_peer_us < 3'000'000);
      if (!active) continue;
      o.canceled = true;
      o.state = 2;
      o.state_us = now;
      ids.push_back(id);
    }
    if (ids.empty()) return 0;
    std::erase_if(reqs_, [&](const wire::FileReqMsg& q) { return std::find(ids.begin(), ids.end(), q.list_id) != ids.end(); });
    for (uint32_t id : ids) {  // 告诉对方：取消（丢了也不要紧，对方再要数据会收到 Gone）
      wire::FileStatusMsg s{};
      s.list_id = id;
      s.file_idx = wire::kFileWholeList;
      s.code = wire::FileCode::Canceled;
      finals_.push_back({s, now + 300'000, 300'000, 2});
    }
  }
  for (uint32_t id : ids) {
    SendStatus(id, wire::kFileWholeList, wire::FileCode::Canceled, 0);
    log::Conn("文件传输：这边取消了清单 #{}", id);
  }
  return static_cast<int>(ids.size());
}

FileService::Counters FileService::counters() {
  std::lock_guard lk(mu_);
  return cnt_;
}

}  // namespace rc
