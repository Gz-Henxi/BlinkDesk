#include "host/cursor_hide.h"

#include <vector>

#include "common/log.h"

namespace rc::host {

namespace {

// 要换的系统标准光标（OCR_*）：箭头、I 字、忙、十字、上箭头、四种缩放、移动、禁止、手、后台忙、帮助、位置、人
const UINT kIds[16] = {32512, 32513, 32514, 32515, 32516, 32642, 32643, 32644,
                       32645, 32646, 32648, 32649, 32650, 32651, 32671, 32672};
constexpr ULONGLONG kIdleMs = 5000;  // 5 秒没动鼠标就换回来（被控端前面有人时也能看到光标）

HCURSOR BlankCursor() {
  BYTE and_mask[128], xor_mask[128];
  memset(and_mask, 0xFF, sizeof(and_mask));  // 全透明
  memset(xor_mask, 0, sizeof(xor_mask));
  return CreateCursor(GetModuleHandleW(nullptr), 0, 0, 32, 32, and_mask, xor_mask);
}

bool IsLocalSystem() {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
  BYTE buf[256];
  DWORD n = 0;
  bool sys = false;
  if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n))
    sys = IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, WinLocalSystemSid) != FALSE;
  CloseHandle(tok);
  return sys;
}

bool ProcessAlive(DWORD pid) {
  HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!p) return GetLastError() == ERROR_ACCESS_DENIED;  // 打不开但存在
  const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
  CloseHandle(p);
  return alive;
}

void ReloadCursorScheme() { SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0); }

}  // namespace

bool ArrowCursorIsBlank() {
  ICONINFO ii{};
  if (!GetIconInfo(LoadCursorW(nullptr, IDC_ARROW), &ii)) return false;
  bool blank = false;
  if (!ii.hbmColor && ii.hbmMask) {
    BITMAP bm{};
    GetObjectW(ii.hbmMask, sizeof(bm), &bm);
    const LONG bytes = bm.bmWidthBytes * bm.bmHeight;
    if (bytes > 0 && bm.bmHeight >= 2) {
      std::vector<BYTE> px(static_cast<size_t>(bytes));
      if (GetBitmapBits(ii.hbmMask, bytes, px.data()) == bytes) {
        const size_t half = px.size() / 2;
        blank = true;
        for (size_t i = 0; i < px.size() && blank; ++i) blank = i < half ? px[i] == 0xFF : px[i] == 0;
      }
    }
  }
  if (ii.hbmMask) DeleteObject(ii.hbmMask);
  if (ii.hbmColor) DeleteObject(ii.hbmColor);
  return blank;
}

void CursorHider::Init() {
  wchar_t v[8] = {};
  if (GetEnvironmentVariableW(L"RC_NO_CURSOR_HIDE", v, 8) && v[0] == L'1') {
    disabled_ = true;
    log::Info("被控端光标：不隐藏（RC_NO_CURSOR_HIDE=1）");
    return;
  }
  mutex_ = CreateMutexW(nullptr, FALSE, L"Local\\BlinkDesk.CursorHideLock");
  map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), L"Local\\BlinkDesk.CursorHide");
  const bool fresh = map_ && GetLastError() != ERROR_ALREADY_EXISTS;
  if (map_) sh_ = static_cast<Shared*>(MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
  if (!sh_ || !mutex_) {
    disabled_ = true;
    log::Warn("被控端光标：建共享内存失败 {}，不隐藏光标", GetLastError());
    return;
  }
  WaitForSingleObject(mutex_, 2000);
  const DWORD owner = static_cast<DWORD>(sh_->owner_pid);
  if (owner && !ProcessAlive(owner)) {
    sh_->owner_pid = 0;
    ReloadCursorScheme();
    log::Info("被控端光标：上一个被控端进程 {} 没换回光标就退出了，已恢复", owner);
  } else if (fresh && ArrowCursorIsBlank()) {
    ReloadCursorScheme();
    log::Info("被控端光标：系统箭头是透明的（上次异常退出），已恢复");
  }
  ReleaseMutex(mutex_);
}

void CursorHider::HideLocked() {
  int ok = 0;
  for (int i = 0; i < 16; ++i) {
    saved_[i] = CopyIcon(LoadCursorW(nullptr, MAKEINTRESOURCEW(kIds[i])));
    HCURSOR b = BlankCursor();
    if (b && SetSystemCursor(b, kIds[i])) ++ok;
    else if (b) DestroyCursor(b);
  }
  mine_ = true;
  sh_->owner_pid = static_cast<LONG>(GetCurrentProcessId());
  log::Conn("被控端光标：控制端在用鼠标，被控端的指针换成透明（{}/16），画面里不再出现第二个鼠标", ok);
}

void CursorHider::RestoreLocked(const char* why) {
  if (IsLocalSystem()) {
    // 系统服务方式：SPI_SETCURSORS 读的是 SYSTEM 账户的光标方案，用刚才存的副本换回用户自己的
    for (int i = 0; i < 16; ++i)
      if (saved_[i] && !SetSystemCursor(saved_[i], kIds[i])) DestroyCursor(saved_[i]);
  } else {
    for (auto& s : saved_)
      if (s) DestroyCursor(s);
    ReloadCursorScheme();  // 普通方式：按用户自己的光标方案原样重载（动画光标也在）
  }
  for (auto& s : saved_) s = nullptr;
  mine_ = false;
  sh_->owner_pid = 0;
  log::Conn("被控端光标：已换回（{}）", why);
}

void CursorHider::OnRemoteMove() {
  if (disabled_ || game_) return;
  InterlockedExchange64(&sh_->last_move_ms, static_cast<LONG64>(GetTickCount64()));
  if (mine_ || sh_->owner_pid != 0) return;
  const DWORD w = WaitForSingleObject(mutex_, 200);
  if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) return;
  if (sh_->owner_pid == 0) HideLocked();
  ReleaseMutex(mutex_);
}

void CursorHider::Tick(bool game, bool has_peer) {
  if (disabled_) return;
  game_ = game;
  const DWORD owner = static_cast<DWORD>(sh_->owner_pid);
  if (mine_) {
    const char* why = nullptr;
    if (game) why = "游戏模式，要看游戏里的光标";
    else if (!has_peer) why = "控制端断开";
    else if (GetTickCount64() - static_cast<ULONGLONG>(sh_->last_move_ms) > kIdleMs) why = "5 秒没动鼠标";
    if (!why) return;
    WaitForSingleObject(mutex_, 2000);
    RestoreLocked(why);
    ReleaseMutex(mutex_);
  } else if (owner && owner != GetCurrentProcessId()) {
    static ULONGLONG last_check = 0;
    if (GetTickCount64() - last_check < 2000) return;
    last_check = GetTickCount64();
    if (ProcessAlive(owner)) return;
    WaitForSingleObject(mutex_, 2000);
    if (static_cast<DWORD>(sh_->owner_pid) == owner) {
      sh_->owner_pid = 0;
      ReloadCursorScheme();
      log::Conn("被控端光标：换光标的进程 {} 已经不在了，已恢复", owner);
    }
    ReleaseMutex(mutex_);
  }
}

void CursorHider::Shutdown() {
  if (disabled_ || !sh_) return;
  if (mine_) {
    WaitForSingleObject(mutex_, 2000);
    RestoreLocked("被控端退出");
    ReleaseMutex(mutex_);
  }
  UnmapViewOfFile(sh_);
  sh_ = nullptr;
  if (map_) CloseHandle(map_);
  if (mutex_) CloseHandle(mutex_);
  map_ = mutex_ = nullptr;
  disabled_ = true;
}

}  // namespace rc::host
