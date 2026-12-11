#include "common/file_clipboard.h"

#include <shlobj.h>
#include <shlwapi.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "common/log.h"

namespace rc {

namespace {

constexpr UINT kMsgPut = WM_APP + 1, kMsgClear = WM_APP + 2, kMsgDrag = WM_APP + 3;
const wchar_t kMarker[] = L"BlinkDesk.RemoteFiles";

UINT CfDesc() {
  static const UINT f = RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW);
  return f;
}
UINT CfContents() {
  static const UINT f = RegisterClipboardFormatW(CFSTR_FILECONTENTS);
  return f;
}
UINT CfEffect() {
  static const UINT f = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
  return f;
}
UINT CfMarker() {
  static const UINT f = RegisterClipboardFormatW(kMarker);
  return f;
}

HGLOBAL Bytes(const void* p, size_t n) {
  HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, n ? n : 1);
  if (!g) return nullptr;
  if (void* d = GlobalLock(g)) {
    std::memcpy(d, p, n);
    GlobalUnlock(g);
  }
  return g;
}

// ---- 一个远程文件的 IStream：Read 时向对方拉数据 ----
class RemoteStream final : public IStream {
 public:
  RemoteStream(FileService* svc, std::shared_ptr<FileService::Reader> rd, const FileItem& it, uint32_t list, uint32_t idx)
      : svc_(svc), rd_(std::move(rd)), item_(it), list_(list), idx_(idx) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** pv) override {
    if (iid == IID_IUnknown || iid == IID_IStream || iid == IID_ISequentialStream) {
      *pv = static_cast<IStream*>(this);
      AddRef();
      return S_OK;
    }
    *pv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = --ref_;
    if (!r) delete this;
    return r;
  }

  HRESULT STDMETHODCALLTYPE Read(void* pv, ULONG cb, ULONG* read) override {
    ULONG got = 0;
    auto* out = static_cast<uint8_t*>(pv);
    while (got < cb && pos_ < item_.size) {
      const int64_t n = rd_->Read(pos_, out + got, cb - got, 30'000);
      if (n <= 0) {
        if (!reported_) {
          reported_ = true;
          svc_->NoteFileDone(list_, idx_, false, rd_->error() != wire::FileFail::None ? rd_->error() : wire::FileFail::Network);
        }
        if (read) *read = 0;
        return STG_E_READFAULT;
      }
      got += static_cast<ULONG>(n);
      pos_ += static_cast<uint64_t>(n);
    }
    if (pos_ >= item_.size && !reported_) {  // 最后一段交出去之前先校验：不对就让资源管理器报错，不留坏文件
      reported_ = true;
      const bool ok = rd_->Verify(static_cast<uint32_t>(15'000 + item_.size / 50'000));
      svc_->NoteFileDone(list_, idx_, ok, ok ? wire::FileFail::None : rd_->error());
      if (!ok) {
        if (read) *read = 0;
        return STG_E_READFAULT;
      }
    }
    if (read) *read = got;
    return got < cb ? S_FALSE : S_OK;
  }
  HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
  HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* np) override {
    int64_t base = 0;
    if (origin == STREAM_SEEK_CUR) base = static_cast<int64_t>(pos_);
    else if (origin == STREAM_SEEK_END) base = static_cast<int64_t>(item_.size);
    else if (origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;
    const int64_t p = base + move.QuadPart;
    if (p < 0) return STG_E_INVALIDFUNCTION;
    pos_ = static_cast<uint64_t>(p);
    if (np) np->QuadPart = pos_;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CopyTo(IStream* dst, ULARGE_INTEGER cb, ULARGE_INTEGER* rd, ULARGE_INTEGER* wr) override {
    std::vector<uint8_t> b(256 * 1024);
    uint64_t left = cb.QuadPart, r = 0, w = 0;
    HRESULT hr = S_OK;
    while (left) {
      ULONG got = 0;
      hr = Read(b.data(), static_cast<ULONG>(std::min<uint64_t>(left, b.size())), &got);
      if (FAILED(hr) || !got) break;
      r += got;
      ULONG put = 0;
      hr = dst->Write(b.data(), got, &put);
      w += put;
      if (FAILED(hr)) break;
      left -= got;
    }
    if (rd) rd->QuadPart = r;
    if (wr) wr->QuadPart = w;
    return FAILED(hr) ? hr : S_OK;
  }
  HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
  HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
  HRESULT STDMETHODCALLTYPE Stat(STATSTG* st, DWORD flag) override {
    *st = {};
    st->type = STGTY_STREAM;
    st->cbSize.QuadPart = item_.size;
    st->mtime = FILETIME{static_cast<DWORD>(item_.mtime), static_cast<DWORD>(item_.mtime >> 32)};
    st->grfMode = STGM_READ;
    if (!(flag & STATFLAG_NONAME)) {
      const std::wstring nm = item_.name.substr(item_.name.find_last_of(L'\\') + 1);
      const size_t bytes = (nm.size() + 1) * sizeof(wchar_t);
      st->pwcsName = static_cast<LPOLESTR>(CoTaskMemAlloc(bytes));
      if (st->pwcsName) std::memcpy(st->pwcsName, nm.c_str(), bytes);
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }

 private:
  ~RemoteStream() = default;
  std::atomic<ULONG> ref_{1};
  FileService* svc_;
  std::shared_ptr<FileService::Reader> rd_;
  FileItem item_;
  uint32_t list_, idx_;
  uint64_t pos_ = 0;
  bool reported_ = false;
};

// ---- 剪贴板上的数据对象 ----
class RemoteDataObject final : public IDataObject {
 public:
  RemoteDataObject(FileService* svc, std::shared_ptr<const FileList> l) : svc_(svc), list_(std::move(l)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** pv) override {
    if (iid == IID_IUnknown || iid == IID_IDataObject) {
      *pv = static_cast<IDataObject*>(this);
      AddRef();
      return S_OK;
    }
    *pv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = --ref_;
    if (!r) delete this;
    return r;
  }

  HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fe, STGMEDIUM* m) override {
    *m = {};
    if (fe->cfFormat == CfDesc() && (fe->tymed & TYMED_HGLOBAL)) {
      const size_t n = list_->items.size();
      std::vector<uint8_t> buf(sizeof(UINT) + n * sizeof(FILEDESCRIPTORW));
      auto* g = reinterpret_cast<FILEGROUPDESCRIPTORW*>(buf.data());
      g->cItems = static_cast<UINT>(n);
      for (size_t i = 0; i < n; ++i) {
        const FileItem& it = list_->items[i];
        FILEDESCRIPTORW& d = g->fgd[i];
        d.dwFlags = FD_ATTRIBUTES | FD_WRITESTIME | FD_PROGRESSUI | FD_UNICODE | (it.dir() ? 0 : FD_FILESIZE);
        d.dwFileAttributes = it.dir() ? FILE_ATTRIBUTE_DIRECTORY : (it.attrs & ~FILE_ATTRIBUTE_DIRECTORY) | FILE_ATTRIBUTE_NORMAL;
        d.ftLastWriteTime = FILETIME{static_cast<DWORD>(it.mtime), static_cast<DWORD>(it.mtime >> 32)};
        d.nFileSizeLow = static_cast<DWORD>(it.size);
        d.nFileSizeHigh = static_cast<DWORD>(it.size >> 32);
        wcsncpy_s(d.cFileName, it.name.c_str(), _TRUNCATE);
      }
      m->tymed = TYMED_HGLOBAL;
      m->hGlobal = Bytes(buf.data(), buf.size());
      return m->hGlobal ? S_OK : E_OUTOFMEMORY;
    }
    if (fe->cfFormat == CfContents() && (fe->tymed & TYMED_ISTREAM)) {
      if (fe->lindex < 0 || static_cast<size_t>(fe->lindex) >= list_->items.size()) return DV_E_LINDEX;
      const FileItem& it = list_->items[static_cast<size_t>(fe->lindex)];
      if (it.dir()) return DV_E_LINDEX;
      auto rd = svc_->OpenReader(list_->id, static_cast<uint32_t>(fe->lindex));
      if (!rd) return E_FAIL;
      log::Conn("文件传输：资源管理器开始读清单 #{} 第 {} 个文件（{} 字节）", list_->id, fe->lindex, it.size);
      m->tymed = TYMED_ISTREAM;
      m->pstm = new RemoteStream(svc_, std::move(rd), it, list_->id, static_cast<uint32_t>(fe->lindex));
      return S_OK;
    }
    if (fe->cfFormat == CfEffect() && (fe->tymed & TYMED_HGLOBAL)) {
      const DWORD e = DROPEFFECT_COPY;
      m->tymed = TYMED_HGLOBAL;
      m->hGlobal = Bytes(&e, sizeof(e));
      return S_OK;
    }
    if (fe->cfFormat == CfMarker() && (fe->tymed & TYMED_HGLOBAL)) {
      m->tymed = TYMED_HGLOBAL;
      m->hGlobal = Bytes(&list_->id, sizeof(list_->id));
      return S_OK;
    }
    return DV_E_FORMATETC;
  }
  HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fe) override {
    if (fe->cfFormat == CfContents()) return (fe->tymed & TYMED_ISTREAM) ? S_OK : DV_E_TYMED;
    if (fe->cfFormat == CfDesc() || fe->cfFormat == CfEffect() || fe->cfFormat == CfMarker())
      return (fe->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
    return DV_E_FORMATETC;
  }
  HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
    if (out) out->ptd = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM* m, BOOL release) override {
    // 资源管理器粘贴完会写「Performed DropEffect」「Paste Succeeded」之类，收下就行
    if (release && m) ReleaseStgMedium(m);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** e) override {
    if (dir != DATADIR_GET) return E_NOTIMPL;
    FORMATETC f[4] = {
        {static_cast<CLIPFORMAT>(CfDesc()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
        {static_cast<CLIPFORMAT>(CfContents()), nullptr, DVASPECT_CONTENT, -1, TYMED_ISTREAM},
        {static_cast<CLIPFORMAT>(CfEffect()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
        {static_cast<CLIPFORMAT>(CfMarker()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
    };
    return SHCreateStdEnumFmtEtc(4, f, e);
  }
  HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
  HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
  HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

 private:
  ~RemoteDataObject() = default;
  std::atomic<ULONG> ref_{1};
  FileService* svc_;
  std::shared_ptr<const FileList> list_;
};

// ---- 拖放源：左键松开就落下，按 Esc 取消 ----
class DropSource final : public IDropSource {
 public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** pv) override {
    if (iid == IID_IUnknown || iid == IID_IDropSource) {
      *pv = static_cast<IDropSource*>(this);
      AddRef();
      return S_OK;
    }
    *pv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = --ref_;
    if (!r) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc, DWORD keys) override {
    if (esc) return DRAGDROP_S_CANCEL;
    if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

 private:
  ~DropSource() = default;
  std::atomic<ULONG> ref_{1};
};

// 本机鼠标左键（按物理键算：左右键交换过的也对）现在是不是按着
bool LeftButtonHeld() {
  const int vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
  return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

}  // namespace

bool RemoteFilesClipboard::IsOurs() { return IsClipboardFormatAvailable(CfMarker()) != FALSE; }

RemoteFilesClipboard::RemoteFilesClipboard(FileService* svc) : svc_(svc) {
  thread_ = std::thread([this] { ThreadMain(); });
  for (int i = 0; i < 200 && !hwnd_.load(); ++i) Sleep(5);
}

RemoteFilesClipboard::~RemoteFilesClipboard() {
  if (HWND h = hwnd_.load()) PostMessageW(h, WM_CLOSE, 0, 0);
  if (thread_.joinable()) thread_.join();
}

void RemoteFilesClipboard::Put(std::shared_ptr<const FileList> l) {
  {
    std::lock_guard lk(mu_);
    pending_ = std::move(l);
  }
  if (HWND h = hwnd_.load()) PostMessageW(h, kMsgPut, 0, 0);
}

void RemoteFilesClipboard::StartDrag(std::shared_ptr<const FileList> l, DWORD ui_thread,
                                     std::function<void(bool dragged, DWORD effect)> done) {
  {
    std::lock_guard lk(mu_);
    drag_pending_ = std::move(l);
    drag_ui_thread_ = ui_thread;
    drag_done_ = std::move(done);
  }
  if (HWND h = hwnd_.load()) PostMessageW(h, kMsgDrag, 0, 0);
}

void RemoteFilesClipboard::Clear() {
  if (HWND h = hwnd_.load()) PostMessageW(h, kMsgClear, 0, 0);
}

LRESULT CALLBACK RemoteFilesClipboard::WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  auto* self = reinterpret_cast<RemoteFilesClipboard*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  if (!self) return DefWindowProcW(h, m, wp, lp);
  switch (m) {
    case kMsgPut: {
      std::shared_ptr<const FileList> l;
      {
        std::lock_guard lk(self->mu_);
        l = std::move(self->pending_);
      }
      if (!l) return 0;
      auto* obj = new RemoteDataObject(self->svc_, l);
      HRESULT hr = E_FAIL;
      for (int i = 0; i < 10 && FAILED(hr = OleSetClipboard(obj)); ++i) Sleep(20);  // 别的程序正开着剪贴板
      if (SUCCEEDED(hr)) {
        if (self->current_) self->current_->Release();
        self->current_ = obj;
        log::Conn("文件传输：对方复制的 {} 个文件已放进本机剪贴板，在资源管理器里粘贴就开始传", l->file_count());
      } else {
        obj->Release();
        log::Warn("文件传输：放进剪贴板失败 0x{:08X}", static_cast<uint32_t>(hr));
      }
      return 0;
    }
    case kMsgDrag: {
      std::shared_ptr<const FileList> l;
      DWORD ui = 0;
      std::function<void(bool, DWORD)> done;
      {
        std::lock_guard lk(self->mu_);
        l = std::move(self->drag_pending_);
        ui = self->drag_ui_thread_;
        done = std::move(self->drag_done_);
      }
      if (!l) return 0;
      if (!LeftButtonHeld()) {  // 清单到之前已经松手了：放进剪贴板，到要放的地方 Ctrl+V
        log::Conn("文件传输：对方拖出来的清单 #{} 到的时候本机左键已经松开，改放进剪贴板", l->id);
        {
          std::lock_guard lk(self->mu_);
          self->pending_ = l;
        }
        SendMessageW(h, kMsgPut, 0, 0);
        if (done) done(false, DROPEFFECT_NONE);
        return 0;
      }
      // 远程窗口的线程正抓着鼠标（按下时 SetCapture）：共用输入状态，DoDragDrop 才接得过来
      const DWORD me = GetCurrentThreadId();
      const bool attached = ui && ui != me && AttachThreadInput(me, ui, TRUE);
      auto* obj = new RemoteDataObject(self->svc_, l);
      auto* src = new DropSource;
      DWORD effect = DROPEFFECT_NONE;
      log::Conn("文件传输：开始在本机拖对方的 {} 个文件（清单 #{}）", l->file_count(), l->id);
      const HRESULT hr = DoDragDrop(obj, src, DROPEFFECT_COPY, &effect);
      if (attached) AttachThreadInput(me, ui, FALSE);
      log::Conn("文件传输：本机拖放结束：{}（0x{:08X}，效果 {}）",
                hr == DRAGDROP_S_DROP ? (effect != DROPEFFECT_NONE ? "放下了" : "放在了不收文件的地方")
                                      : hr == DRAGDROP_S_CANCEL ? "取消了" : "出错",
                static_cast<uint32_t>(hr), effect);
      src->Release();
      obj->Release();
      if (done) done(true, hr == DRAGDROP_S_DROP ? effect : DROPEFFECT_NONE);
      return 0;
    }
    case kMsgClear:
      if (self->current_) {
        if (OleIsCurrentClipboard(self->current_) == S_OK) OleSetClipboard(nullptr);
        self->current_->Release();
        self->current_ = nullptr;
      }
      return 0;
    case WM_CLOSE:
      if (self->current_) {
        if (OleIsCurrentClipboard(self->current_) == S_OK) OleSetClipboard(nullptr);
        self->current_->Release();
        self->current_ = nullptr;
      }
      DestroyWindow(h);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}

void RemoteFilesClipboard::ThreadMain() {
  const HRESULT ole = OleInitialize(nullptr);
  WNDCLASSW wc{};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"RcRemoteFilesClipboard";
  RegisterClassW(&wc);
  HWND h = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (h) {
    SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    hwnd_ = h;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  hwnd_ = nullptr;
  if (SUCCEEDED(ole)) OleUninitialize();
}

}  // namespace rc
