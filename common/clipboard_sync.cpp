#include "common/clipboard_sync.h"

#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <string_view>

#include "common/clock.h"
#include "common/log.h"

namespace rc {

using Microsoft::WRL::ComPtr;

namespace {
constexpr size_t kWindow = 64;                    // 同时在途的块数
constexpr uint64_t kResendUs = 300'000;           // 一块 300 ms 没确认就重发
constexpr uint64_t kGiveUpUs = 20'000'000;        // 20 秒没有任何进展就放弃
constexpr uint64_t kStaleInUs = 2'000'000;        // 接收中的内容 2 秒没新块，旧编号的新传输也接受（对端重启过）
constexpr size_t kMaxText = 4u << 20;             // 文字最多 4 MB（UTF-8）
constexpr size_t kMaxImage = 32u << 20;           // 图片最多 32 MB（PNG）
constexpr UINT kMsgPush = WM_APP + 1;             // 把当前剪贴板发给对方
constexpr UINT kMsgApply = WM_APP + 2;            // 收齐了，写进剪贴板
constexpr UINT_PTR kTimerTick = 1, kTimerDebounce = 2;

size_t HashOf(wire::ClipFormat f, const std::vector<uint8_t>& d) {
  return std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char*>(d.data()), d.size())) ^
         (static_cast<size_t>(f) * 0x9e3779b97f4a7c15ull);
}

const char* FmtName(wire::ClipFormat f) { return f == wire::ClipFormat::Png ? "图片" : "文字"; }

std::string SizeStr(size_t n) {
  if (n < 1024) return std::format("{} 字节", n);
  if (n < (1u << 20)) return std::format("{:.1f} KB", n / 1024.0);
  return std::format("{:.1f} MB", n / 1048576.0);
}

bool OpenClip(HWND h) {
  for (int i = 0; i < 20; ++i) {  // 别的程序正开着剪贴板时会失败，等一会儿再试
    if (OpenClipboard(h)) return true;
    Sleep(15);
  }
  return false;
}

ComPtr<IWICImagingFactory> Wic() {
  ComPtr<IWICImagingFactory> f;
  CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
  return f;
}

// HBITMAP → PNG 字节
bool EncodePng(HBITMAP hbm, std::vector<uint8_t>* out) {
  auto f = Wic();
  if (!f) return false;
  ComPtr<IWICBitmap> bmp;
  if (FAILED(f->CreateBitmapFromHBITMAP(hbm, nullptr, WICBitmapIgnoreAlpha, &bmp))) return false;
  ComPtr<IStream> st;
  if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st))) return false;
  ComPtr<IWICBitmapEncoder> enc;
  if (FAILED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
  if (FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache))) return false;
  ComPtr<IWICBitmapFrameEncode> fr;
  if (FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr))) return false;
  UINT w = 0, h = 0;
  bmp->GetSize(&w, &h);
  WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
  fr->SetSize(w, h);
  fr->SetPixelFormat(&pf);
  if (FAILED(fr->WriteSource(bmp.Get(), nullptr)) || FAILED(fr->Commit()) || FAILED(enc->Commit())) return false;
  HGLOBAL hg = nullptr;
  GetHGlobalFromStream(st.Get(), &hg);
  STATSTG ss{};
  st->Stat(&ss, STATFLAG_NONAME);
  const size_t n = static_cast<size_t>(ss.cbSize.QuadPart);
  const void* p = GlobalLock(hg);
  if (!p) return false;
  out->assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
  GlobalUnlock(hg);
  return true;
}

// PNG 字节 → CF_DIB（32 位、自下而上）
HGLOBAL PngToDib(const std::vector<uint8_t>& png, UINT* ow, UINT* oh) {
  auto f = Wic();
  if (!f) return nullptr;
  ComPtr<IWICStream> st;
  if (FAILED(f->CreateStream(&st)) ||
      FAILED(st->InitializeFromMemory(const_cast<BYTE*>(png.data()), static_cast<DWORD>(png.size()))))
    return nullptr;
  ComPtr<IWICBitmapDecoder> dec;
  if (FAILED(f->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec))) return nullptr;
  ComPtr<IWICBitmapFrameDecode> fr;
  if (FAILED(dec->GetFrame(0, &fr))) return nullptr;
  ComPtr<IWICFormatConverter> cv;
  if (FAILED(f->CreateFormatConverter(&cv)) ||
      FAILED(cv->Initialize(fr.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                            WICBitmapPaletteTypeCustom)))
    return nullptr;
  UINT w = 0, h = 0;
  cv->GetSize(&w, &h);
  if (w == 0 || h == 0 || w > 32768 || h > 32768) return nullptr;
  const size_t stride = static_cast<size_t>(w) * 4, bytes = stride * h;
  std::vector<uint8_t> px(bytes);
  if (FAILED(cv->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(bytes), px.data()))) return nullptr;
  HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bytes);
  if (!hg) return nullptr;
  auto* bi = static_cast<BITMAPINFOHEADER*>(GlobalLock(hg));
  *bi = {};
  bi->biSize = sizeof(BITMAPINFOHEADER);
  bi->biWidth = static_cast<LONG>(w);
  bi->biHeight = static_cast<LONG>(h);  // 正数 = 自下而上
  bi->biPlanes = 1;
  bi->biBitCount = 32;
  bi->biCompression = BI_RGB;
  bi->biSizeImage = static_cast<DWORD>(bytes);
  uint8_t* dst = reinterpret_cast<uint8_t*>(bi + 1);
  for (UINT y = 0; y < h; ++y) std::memcpy(dst + (h - 1 - y) * stride, px.data() + y * stride, stride);
  GlobalUnlock(hg);
  *ow = w;
  *oh = h;
  return hg;
}

HGLOBAL BytesToGlobal(const void* p, size_t n) {
  HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, n ? n : 1);
  if (!hg) return nullptr;
  void* d = GlobalLock(hg);
  if (n) std::memcpy(d, p, n);
  GlobalUnlock(hg);
  return hg;
}

}  // namespace

// ================= ClipTransfer =================

ClipTransfer::ClipTransfer(SendFn send, DoneFn done, Channel ch)
    : send_(std::move(send)), done_(std::move(done)), ch_(std::move(ch)), out_id_(static_cast<uint32_t>(NowUs() / 1000)) {}

void ClipTransfer::Offer(wire::ClipFormat format, std::vector<uint8_t> data, uint64_t now) {
  std::lock_guard lk(mu_);
  if (out_active_) stats_.sends_failed++;  // 上一份还没发完就被新的顶掉
  out_id_++;
  out_fmt_ = format;
  out_ = std::move(data);
  out_count_ = std::max<size_t>(1, (out_.size() + wire::kClipChunkPayload - 1) / wire::kClipChunkPayload);
  out_acked_.assign(out_count_, 0);
  out_sent_at_.assign(out_count_, 0);
  out_next_ = out_acked_n_ = 0;
  out_progress_us_ = now;
  out_active_ = true;
  Pump(now);
}

void ClipTransfer::SendChunk(size_t i, uint64_t now, bool resend) {
  wire::ClipChunkHdr h{};
  h.xfer_id = out_id_;
  h.total = static_cast<uint32_t>(out_.size());
  h.idx = static_cast<uint16_t>(i);
  h.count = static_cast<uint16_t>(out_count_);
  h.format = out_fmt_;
  const size_t off = i * wire::kClipChunkPayload;
  const size_t n = std::min(wire::kClipChunkPayload, out_.size() - std::min(off, out_.size()));
  std::vector<uint8_t> body(sizeof(h) + n);
  std::memcpy(body.data(), &h, sizeof(h));
  if (n) std::memcpy(body.data() + sizeof(h), out_.data() + off, n);
  out_sent_at_[i] = now;
  if (resend)
    stats_.chunks_resent++;
  else
    stats_.chunks_sent++;
  send_(ch_.chunk, body);
}

void ClipTransfer::Pump(uint64_t now) {
  while (out_active_ && out_next_ < out_count_ && out_next_ - out_acked_n_ < kWindow) SendChunk(out_next_++, now, false);
}

void ClipTransfer::OnAck(const uint8_t* body, size_t len, uint64_t now) {
  if (len < sizeof(wire::ClipAckMsg)) return;
  wire::ClipAckMsg a;
  std::memcpy(&a, body, sizeof(a));
  std::lock_guard lk(mu_);
  if (!out_active_ || a.xfer_id != out_id_ || a.idx >= out_count_ || out_acked_[a.idx]) return;
  out_acked_[a.idx] = 1;
  out_acked_n_++;
  out_progress_us_ = now;
  if (out_acked_n_ == out_count_) {
    out_active_ = false;
    stats_.sends_done++;
    out_.clear();
    out_.shrink_to_fit();
    return;
  }
  Pump(now);
}

void ClipTransfer::Tick(uint64_t now) {
  std::lock_guard lk(mu_);
  if (!out_active_) return;
  if (now - out_progress_us_ > kGiveUpUs) {
    out_active_ = false;
    stats_.sends_failed++;
    out_.clear();
    return;
  }
  size_t resent = 0;
  for (size_t i = 0; i < out_next_ && resent < kWindow; ++i) {
    if (!out_acked_[i] && now - out_sent_at_[i] >= kResendUs) {
      SendChunk(i, now, true);
      resent++;
    }
  }
  Pump(now);
}

void ClipTransfer::OnChunk(const uint8_t* body, size_t len, uint64_t now) {
  if (len < sizeof(wire::ClipChunkHdr)) return;
  wire::ClipChunkHdr h;
  std::memcpy(&h, body, sizeof(h));
  const size_t n = len - sizeof(h);
  size_t max_total = 0;
  if (ch_.limit)
    max_total = ch_.limit(h.format);
  else if (h.format == wire::ClipFormat::Text || h.format == wire::ClipFormat::Png)
    max_total = h.format == wire::ClipFormat::Png ? kMaxImage : kMaxText;
  if (max_total == 0 || h.count == 0 ||
      h.idx >= h.count || h.total > max_total ||
      h.count != std::max<size_t>(1, (h.total + wire::kClipChunkPayload - 1) / wire::kClipChunkPayload))
    return;
  const size_t off = static_cast<size_t>(h.idx) * wire::kClipChunkPayload;
  if (n != std::min(wire::kClipChunkPayload, h.total - std::min<size_t>(off, h.total))) return;

  std::vector<uint8_t> done_data;
  wire::ClipFormat done_fmt{};
  {
    std::lock_guard lk(mu_);
    // 先确认（重复块也确认：对方可能没收到上次的确认）
    wire::ClipAckMsg a{h.xfer_id, h.idx, 0};
    std::vector<uint8_t> ab(sizeof(a));
    std::memcpy(ab.data(), &a, sizeof(a));
    send_(ch_.ack, ab);

    if (h.xfer_id != in_id_) {
      const bool newer = static_cast<int32_t>(h.xfer_id - in_id_) > 0;
      if (!newer && in_id_ != 0 && now - in_last_us_ < kStaleInUs) return;  // 迟到的旧内容，别打断正在收的
      in_id_ = h.xfer_id;
      in_done_ = false;
      in_fmt_ = h.format;
      in_.assign(h.total, 0);
      in_have_.assign(h.count, 0);
      in_have_n_ = 0;
    }
    in_last_us_ = now;
    if (in_done_ || in_have_[h.idx]) return;
    if (n) std::memcpy(in_.data() + off, body + sizeof(h), n);
    in_have_[h.idx] = 1;
    if (++in_have_n_ < in_have_.size()) return;
    in_done_ = true;
    stats_.receives_done++;
    done_data = std::move(in_);
    in_.clear();
    done_fmt = in_fmt_;
  }
  if (done_) done_(done_fmt, std::move(done_data));
}

ClipTransfer::Stats ClipTransfer::stats() const {
  std::lock_guard lk(mu_);
  return stats_;
}

bool ClipTransfer::sending() const {
  std::lock_guard lk(mu_);
  return out_active_;
}

// ================= ClipboardSync =================

ClipboardSync::ClipboardSync(ClipTransfer::SendFn send, std::string who)
    : who_(std::move(who)),
      xfer_(std::move(send), [this](wire::ClipFormat f, std::vector<uint8_t> d) { OnReceived(f, std::move(d)); }) {
  thread_ = std::thread([this] { ThreadMain(); });
  for (int i = 0; i < 200 && !hwnd_.load(); ++i) Sleep(5);  // 等窗口建好，之后 PushCurrent 才投递得到
}

ClipboardSync::~ClipboardSync() {
  if (HWND h = hwnd_.load()) PostMessageW(h, WM_CLOSE, 0, 0);
  if (thread_.joinable()) thread_.join();
}

bool ClipboardSync::HandlePacket(wire::MsgType t, const uint8_t* body, size_t len) {
  if (t == wire::MsgType::ClipChunk) {
    xfer_.OnChunk(body, len, NowUs());
    return true;
  }
  if (t == wire::MsgType::ClipAck) {
    xfer_.OnAck(body, len, NowUs());
    return true;
  }
  return false;
}

void ClipboardSync::PushCurrent() {
  if (HWND h = hwnd_.load()) PostMessageW(h, kMsgPush, 0, 0);
}

void ClipboardSync::OnReceived(wire::ClipFormat fmt, std::vector<uint8_t> data) {
  {
    std::lock_guard lk(pend_mu_);
    pend_fmt_ = fmt;
    pending_ = std::move(data);
    have_pending_ = true;
  }
  if (HWND h = hwnd_.load()) PostMessageW(h, kMsgApply, 0, 0);
}

LRESULT CALLBACK ClipboardSync::WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  auto* self = reinterpret_cast<ClipboardSync*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  if (!self) return DefWindowProcW(h, m, wp, lp);
  switch (m) {
    case WM_CLIPBOARDUPDATE:
      if (GetClipboardSequenceNumber() != self->own_seq_) SetTimer(h, kTimerDebounce, 150, nullptr);
      return 0;
    case WM_TIMER:
      if (wp == kTimerTick) {
        self->xfer_.Tick(NowUs());
      } else if (wp == kTimerDebounce) {
        KillTimer(h, kTimerDebounce);
        self->ReadAndSend(false);
      }
      return 0;
    case kMsgPush:
      self->ReadAndSend(true);
      return 0;
    case kMsgApply: {
      wire::ClipFormat f;
      std::vector<uint8_t> d;
      {
        std::lock_guard lk(self->pend_mu_);
        if (!self->have_pending_) return 0;
        self->have_pending_ = false;
        f = self->pend_fmt_;
        d = std::move(self->pending_);
        self->pending_.clear();
      }
      self->Apply(f, d);
      return 0;
    }
    case WM_CLOSE:
      RemoveClipboardFormatListener(h);
      DestroyWindow(h);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}

void ClipboardSync::ThreadMain() {
  const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  WNDCLASSW wc{};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"RcClipboardSync";
  RegisterClassW(&wc);
  HWND h = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (!h) {
    log::Warn("剪贴板同步：建窗口失败 {}", GetLastError());
    if (SUCCEEDED(co)) CoUninitialize();
    return;
  }
  SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  if (!AddClipboardFormatListener(h)) log::Warn("剪贴板同步：监听剪贴板失败 {}", GetLastError());
  SetTimer(h, kTimerTick, 50, nullptr);
  own_seq_ = GetClipboardSequenceNumber();
  hwnd_ = h;
  log::Conn("剪贴板同步已开启（{}，文字 + 图片）", who_);
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
  hwnd_ = nullptr;
  if (SUCCEEDED(co)) CoUninitialize();
}

void ClipboardSync::ReadAndSend(bool force) {
  if (!active_) return;
  HWND h = hwnd_.load();
  if (!OpenClip(h)) {
    log::Warn("剪贴板同步：打不开剪贴板（被别的程序占着）");
    return;
  }
  wire::ClipFormat fmt = wire::ClipFormat::Text;
  std::vector<uint8_t> data;
  HBITMAP bm_copy = nullptr;
  bool too_big = false, have = false;
  static const UINT kPng = RegisterClipboardFormatW(L"PNG");
  static const UINT kRemote = RegisterClipboardFormatW(L"BlinkDesk.RemoteFiles");
  // 复制的是文件 / 文件夹 → 只发清单（文件名、大小），对方粘贴时再拉内容
  if (IsClipboardFormatAvailable(kRemote)) {  // 是我们自己放的「对方的文件」：不发回去
    CloseClipboard();
    return;
  }
  if (IsClipboardFormatAvailable(CF_HDROP)) {
    std::vector<std::wstring> paths;
    if (HANDLE hd = GetClipboardData(CF_HDROP)) {
      if (auto drop = static_cast<HDROP>(hd)) {
        const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
          const UINT len = DragQueryFileW(drop, i, nullptr, 0);
          std::wstring p(len, L'\0');
          DragQueryFileW(drop, i, p.data(), len + 1);
          paths.push_back(std::move(p));
        }
      }
    }
    CloseClipboard();
    if (paths.empty() || !on_copy_files) return;
    std::wstring joined;
    for (auto& p : paths) joined += p + L"|";
    const size_t hs = std::hash<std::wstring>{}(joined) ^ 0x5f17e5ull;
    const uint64_t now = NowUs();
    if (!force && hs == last_files_hash_ && now - last_files_us_ < 2'000'000) return;
    last_files_hash_ = hs;
    last_files_us_ = now;
    log::Conn("剪贴板同步：复制了 {} 个文件 / 文件夹，发清单给对方", paths.size());
    on_copy_files(std::move(paths));
    return;
  }
  if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
    if (HANDLE hd = GetClipboardData(CF_UNICODETEXT)) {
      if (const auto* w = static_cast<const wchar_t*>(GlobalLock(hd))) {
        const size_t cap = GlobalSize(hd) / sizeof(wchar_t);
        size_t len = 0;
        while (len < cap && w[len]) ++len;
        const int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
        if (static_cast<size_t>(n) > kMaxText) {
          too_big = true;
        } else {
          data.resize(n);
          if (n) WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), reinterpret_cast<char*>(data.data()), n, nullptr, nullptr);
          have = true;
        }
        GlobalUnlock(hd);
      }
    }
  } else if (kPng && IsClipboardFormatAvailable(kPng)) {  // 浏览器、Office 复制图片会带现成的 PNG（保留透明）
    if (HANDLE hd = GetClipboardData(kPng)) {
      const size_t n = GlobalSize(hd);
      if (n > kMaxImage) {
        too_big = true;
      } else if (const void* p = GlobalLock(hd)) {
        data.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
        GlobalUnlock(hd);
        fmt = wire::ClipFormat::Png;
        have = true;
      }
    }
  } else if (IsClipboardFormatAvailable(CF_BITMAP)) {  // 截图工具等：只有位图，复制一份后关掉剪贴板再压缩
    if (HANDLE hd = GetClipboardData(CF_BITMAP))
      bm_copy = static_cast<HBITMAP>(CopyImage(hd, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
  }
  CloseClipboard();
  if (bm_copy) {
    if (EncodePng(bm_copy, &data)) {
      fmt = wire::ClipFormat::Png;
      if (data.size() > kMaxImage)
        too_big = true;
      else
        have = true;
    } else {
      log::Warn("剪贴板同步：图片转 PNG 失败");
    }
    DeleteObject(bm_copy);
  }
  if (too_big) {
    log::Conn("剪贴板同步：内容太大没有发送（文字上限 4 MB，图片上限 32 MB）");
    return;
  }
  if (!have) return;  // 文件、空剪贴板等暂不支持的内容
  const size_t hs = HashOf(fmt, data);
  if (!force && hs == last_hash_) return;
  last_hash_ = hs;
  log::Conn("剪贴板同步：发送{} {}", FmtName(fmt), SizeStr(data.size()));
  xfer_.Offer(fmt, std::move(data), NowUs());
}

void ClipboardSync::Apply(wire::ClipFormat fmt, const std::vector<uint8_t>& data) {
  HWND h = hwnd_.load();
  HGLOBAL g1 = nullptr, g2 = nullptr;
  static const UINT kPng = RegisterClipboardFormatW(L"PNG");
  UINT w = 0, ht = 0;
  if (fmt == wire::ClipFormat::Text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), nullptr, 0);
    std::wstring ws(static_cast<size_t>(n), L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), ws.data(), n);
    g1 = BytesToGlobal(ws.c_str(), (ws.size() + 1) * sizeof(wchar_t));
  } else {
    g1 = PngToDib(data, &w, &ht);
    if (!g1) {
      log::Warn("剪贴板同步：收到的图片解不开（{}）", SizeStr(data.size()));
      return;
    }
    g2 = BytesToGlobal(data.data(), data.size());
  }
  if (!g1 || !OpenClip(h)) {
    log::Warn("剪贴板同步：写剪贴板失败（被别的程序占着）");
    if (g1) GlobalFree(g1);
    if (g2) GlobalFree(g2);
    return;
  }
  EmptyClipboard();
  if (!SetClipboardData(fmt == wire::ClipFormat::Text ? CF_UNICODETEXT : CF_DIB, g1)) GlobalFree(g1);
  if (g2 && !(kPng && SetClipboardData(kPng, g2))) GlobalFree(g2);
  CloseClipboard();
  own_seq_ = GetClipboardSequenceNumber();
  last_hash_ = HashOf(fmt, data);
  if (fmt == wire::ClipFormat::Text)
    log::Conn("剪贴板同步：收到文字 {}，已放进本机剪贴板", SizeStr(data.size()));
  else
    log::Conn("剪贴板同步：收到图片 {}×{}（{}），已放进本机剪贴板", w, ht, SizeStr(data.size()));
}

}  // namespace rc
