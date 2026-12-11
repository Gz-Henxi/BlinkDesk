#include "host/input/sendinput_injector.h"

#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <string>

#include "common/log.h"

namespace rc::host {

namespace {

void FollowInputDesktop() {
  HDESK d = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (d && !SetThreadDesktop(d)) CloseDesktop(d);
}

DWORD ButtonFlag(wire::MouseBtn b, bool down, DWORD* data) {
  *data = 0;
  switch (b) {
    case wire::MouseBtn::Left: return down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    case wire::MouseBtn::Right: return down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
    case wire::MouseBtn::Middle: return down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
    case wire::MouseBtn::X1: *data = XBUTTON1; return down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
    case wire::MouseBtn::X2: *data = XBUTTON2; return down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
  }
  return 0;
}

// 进程是否以管理员（提升）权限运行；查不到返回 -1（对方权限比我们高时常见）
int IsElevated(HANDLE process) {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &tok)) return -1;
  TOKEN_ELEVATION e{};
  DWORD n = 0;
  BOOL ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n);
  CloseHandle(tok);
  return ok ? (e.TokenIsElevated ? 1 : 0) : -1;
}

// 进程的完整性级别 RID：0x2000 普通、0x3000 高（管理员）、0x4000 系统；查不到返回 -1
int IntegrityRid(HANDLE process) {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &tok)) return -1;
  DWORD n = 0;
  GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &n);
  std::vector<uint8_t> buf(n ? n : 1);
  int rid = -1;
  if (n && GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), n, &n)) {
    auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
    rid = static_cast<int>(*GetSidSubAuthority(til->Label.Sid, *GetSidSubAuthorityCount(til->Label.Sid) - 1));
  }
  CloseHandle(tok);
  return rid;
}

// 本进程是不是以 SYSTEM（系统服务）完整性运行。内部版本 21 诊断：VMware 的虚拟机画面是 vmware-vmx.exe 的
// 子窗口，完整性 0x4000（系统级），管理员（0x3000）也送不进去（UIPI）。只有被控端作为系统服务运行时才能操作 VMware
bool SelfElevated() {
  static const bool v = IntegrityRid(GetCurrentProcess()) >= 0x4000;
  return v;
}


// 光标处是不是 VMware 窗口的客户区（菜单、标签页、虚拟机画面）。标题栏、边框、最小化/关闭按钮不算
bool IsVmwareClientArea(POINT pt) {
  HWND w = WindowFromPoint(pt);
  HWND root = w ? GetAncestor(w, GA_ROOT) : nullptr;
  DWORD pid = 0;
  if (!root || !GetWindowThreadProcessId(root, &pid) || !pid) return false;
  bool vmware = false;
  if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, path, &len)) {
      std::wstring exe(path, len);
      exe = exe.substr(exe.find_last_of(L'\\') + 1);
      for (auto& c : exe) c = static_cast<wchar_t>(towlower(c));
      vmware = exe.rfind(L"vmware", 0) == 0 || exe.rfind(L"vmplayer", 0) == 0;
    }
    CloseHandle(p);
  }
  if (!vmware) return false;
  DWORD_PTR hit = HTNOWHERE;
  if (!SendMessageTimeoutW(root, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y), SMTO_ABORTIFHUNG, 100, &hit)) return true;
  return hit == HTCLIENT;
}

// 这一点是不是虚拟机画面本身（vmware-vmx.exe 的子窗口），VMware 的菜单、标签页、工具栏不算
bool IsVmView(POINT pt) {
  HWND w = WindowFromPoint(pt);
  DWORD pid = 0;
  if (!w || !GetWindowThreadProcessId(w, &pid) || !pid) return false;
  bool yes = false;
  if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, path, &len)) {
      std::wstring exe(path, len);
      exe = exe.substr(exe.find_last_of(L'\\') + 1);
      for (auto& c : exe) c = static_cast<wchar_t>(towlower(c));
      yes = exe == L"vmware-vmx.exe";
    }
    CloseHandle(p);
  }
  return yes;
}
}  // namespace

// 诊断「点不了」：普通权限的 SendInput 点不到管理员窗口（UIPI），而且 Windows 不报错，只能这样查
void SendInputInjector::LogClickTarget() {
  if (click_logs_ >= 50) return;
  ++click_logs_;
  // 进程名 + 是否管理员（-1 = 查不到，通常说明对方权限比我们高）
  auto proc_info = [](DWORD pid, std::wstring* exe, int* elevated) {
    *exe = L"?";
    *elevated = -1;
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
      wchar_t path[MAX_PATH];
      DWORD len = MAX_PATH;
      if (QueryFullProcessImageNameW(p, 0, path, &len)) {
        *exe = path;
        *exe = exe->substr(exe->find_last_of(L'\\') + 1);
      }
      *elevated = IsElevated(p);
      CloseHandle(p);
    }
  };
  POINT pt{};
  GetCursorPos(&pt);
  HWND w = WindowFromPoint(pt);
  HWND top = w ? GetAncestor(w, GA_ROOT) : nullptr;
  DWORD pid = 0, child_pid = 0;
  if (top) GetWindowThreadProcessId(top, &pid);
  if (w) GetWindowThreadProcessId(w, &child_pid);
  wchar_t title[128] = L"";
  if (top) GetWindowTextW(top, title, 128);
  std::wstring exe, fg_exe, child_exe;
  int elevated = -1, fg_elevated = -1, child_elevated = -1;
  proc_info(pid, &exe, &elevated);
  proc_info(child_pid, &child_exe, &child_elevated);
  static const int self_elevated = IsElevated(GetCurrentProcess());
  static const int self_il = IntegrityRid(GetCurrentProcess());
  HWND fg = GetForegroundWindow();
  DWORD fg_pid = 0;
  if (fg) GetWindowThreadProcessId(fg, &fg_pid);
  proc_info(fg_pid, &fg_exe, &fg_elevated);
  // 鼠标正下方那个子窗口的完整性级别：VMware 的虚拟机画面是子窗口，可能属于另一个高权限进程（vmware-vmx），
  // 只看顶层窗口会漏掉（之前的诊断就漏了）。比本进程高就会被 Windows 的 UIPI 静默丢掉模拟输入
  int child_il = -1;
  if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child_pid)) {
    child_il = IntegrityRid(p);
    CloseHandle(p);
  }
  const bool uipi = (child_il < 0 || child_il > self_il || elevated != 0 || fg_elevated == 1) && self_elevated != 1;
  log::Info("点击诊断：光标 ({},{}) 窗口「{}」{} pid {} 管理员={} | 鼠标下子窗口 {} pid {} 完整性 0x{:X} | 前台 {} pid {} "
            "管理员={} | 本进程管理员={} 完整性 0x{:X}{}",
            pt.x, pt.y, log::Narrow(title), log::Narrow(exe), pid, elevated, log::Narrow(child_exe), child_pid,
            child_il < 0 ? 0 : child_il, log::Narrow(fg_exe), fg_pid, fg_elevated, self_elevated, self_il,
            uipi ? "  ← 目标可能是更高权限的程序，普通权限的模拟点击会被 Windows 丢掉，请以管理员身份运行被控端" : "");
}

void SendInputInjector::OnMoveBlocked() {
  const ULONGLONG now = GetTickCount64();
  if (now - last_unblock_ms_ < 1000) return;  // 给上一次处理留时间生效
  last_unblock_ms_ = now;
  HWND fg = GetForegroundWindow();
  DWORD pid = 0;
  if (fg) GetWindowThreadProcessId(fg, &pid);
  std::wstring exe = L"?";
  if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, path, &len)) {
      exe = path;
      exe = exe.substr(exe.find_last_of(L'\\') + 1);
    }
    CloseHandle(p);
  }
  std::wstring lower = exe;
  for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
  const bool vmware = lower.rfind(L"vmware", 0) == 0 || lower.rfind(L"vmplayer", 0) == 0;
  ++unblock_count_;
  if (!vmware) {
    // 其他程序只记录，不再抢光标
    if (unblock_count_ <= 10)
      log::Warn("鼠标移动没生效（光标不跟着走），前台程序是 {}（pid {}）", log::Narrow(exe), pid);
    return;
  }
  // 结论：VMware 窗口内部不接受任何 SendInput 模拟的鼠标和按键——悬停能变色，
  // 点击、拖边框全无效；但点击会让它「抓住」鼠标，抓住后连模拟的 Ctrl+Alt 也不认，前台也切不走，
  // 光标定死，里外都点不了。
  // 所以：点击 VMware 窗口内部的点击在注入前就拦下（见 Inject 的 MouseButton）；万一还是被抓住
  // （比如从任务栏点出来时它自己抓），就把 VMware 最小化——最小化不经过它的输入钩子，能把鼠标收回来。
  // 更正：根因是权限——虚拟机画面属于 vmware-vmx.exe（SYSTEM，0x4000），比被控端高，Windows（UIPI）丢掉了模拟输入；
  // 市面远程软件都以系统服务运行。被控端以系统服务（SYSTEM）运行时 VMware 能正常操作，这里不再干预
  if (SelfElevated()) {
    // 现象：点进虚拟机后，鼠标移回本机桌面什么都点不了、滚轮也不动，按 Ctrl+Alt+F
    // 缩小窗口（Ctrl+Alt 顺带传了过来，正好是 VMware 的「放开鼠标」键）才出来。VMware 抓住鼠标后用钩子吞掉所有鼠标输入，
    // 远程发来的也一样。所以：目标点已经在虚拟机画面外面、光标却还卡着 → 替用户按一下 Ctrl+Alt，再把光标放过去。
    // 目标还在虚拟机画面里就不动（没装 VMware Tools 的虚拟机本来就会把光标拉回去，那是正常操作）
    POINT tgt = last_target_;
    const bool inside_vm_view = IsVmView(tgt);
    if (inside_vm_view) {
      if (unblock_count_ <= 10)
        log::Info("鼠标被 {} 抓住，目标在虚拟机画面里（视为正常操作虚拟机，不干预）", log::Narrow(exe));
      return;
    }
    const bool ctrl_held = keys_down_.count(0x1D) || keys_down_.count(0x1D | 0x10000);
    const bool alt_held = keys_down_.count(0x38) || keys_down_.count(0x38 | 0x10000);
    if (!ctrl_held && !alt_held) {
      INPUT k[4]{};
      const WORD sc[2] = {0x1D, 0x38};  // 左 Ctrl、左 Alt
      for (int i = 0; i < 4; ++i) {
        k[i].type = INPUT_KEYBOARD;
        k[i].ki.wScan = sc[i < 2 ? i : 3 - i];
        k[i].ki.dwFlags = KEYEVENTF_SCANCODE | (i >= 2 ? KEYEVENTF_KEYUP : 0);
      }
      Send(k, 4);
    }
    Sleep(60);
    SetCursorPos(tgt.x, tgt.y);
    ++vm_release_count_;
    if (vm_release_count_ <= 20)
      log::Info("VMware 抓着鼠标、远程鼠标已移到虚拟机外 ({},{})：自动按 Ctrl+Alt 让它放开（第 {} 次）", tgt.x, tgt.y,
                vm_release_count_);
    return;
  }
  ShowWindowAsync(fg, SW_MINIMIZE);
  Sleep(150);
  SetCursorPos(last_target_.x, last_target_.y);
  if (unblock_count_ <= 10)
    log::Warn("鼠标被 {}（pid {}）抓住，光标不动：已把它最小化，收回鼠标（VMware 不接受远程模拟的输入）",
              log::Narrow(exe), pid);
}

bool SendInputInjector::Send(INPUT* in, UINT n) {
  for (UINT i = 0; i < n; ++i) {
    if (in[i].type == INPUT_KEYBOARD) in[i].ki.dwExtraInfo = wire::kInjectedMagic;
    if (in[i].type == INPUT_MOUSE) in[i].mi.dwExtraInfo = wire::kInjectedMagic;
  }
  if (SendInput(n, in, sizeof(INPUT)) == n) return true;
  // 输入桌面切换（UAC/锁屏）后会失败：跟随一次再试。普通权限切不到安全桌面，M3 解决
  FollowInputDesktop();
  if (SendInput(n, in, sizeof(INPUT)) == n) return true;
  counts_.failed++;
  static int warned = 0;
  if (warned++ < 5) log::Warn("SendInput 失败 {}（目标在安全桌面或更高权限窗口，M3 由服务进程解决）", GetLastError());
  return false;
}

void SendInputInjector::Inject(const wire::InputMsg& m) {
  INPUT in{};
  switch (m.kind) {
    case wire::InputKind::KeyDown:
    case wire::InputKind::KeyUp: {
      bool up = m.kind == wire::InputKind::KeyUp;
      bool ext = (m.flags & 1) != 0;
      in.type = INPUT_KEYBOARD;
      in.ki.wScan = m.scancode;
      in.ki.dwFlags = KEYEVENTF_SCANCODE | (ext ? KEYEVENTF_EXTENDEDKEY : 0) | (up ? KEYEVENTF_KEYUP : 0);
      counts_.keys++;
      uint32_t key = m.scancode | (ext ? 0x10000u : 0u);
      if (up)
        keys_down_.erase(key);
      else
        keys_down_.insert(key);
      Send(&in, 1);
      // 用户按了 Ctrl+Alt（VMware 的释放键）：VMware 已经松开鼠标，退出游戏模式
      if (!up && vm_grab_hint_) {
        const bool ctrl = keys_down_.count(0x1D) || keys_down_.count(0x1D | 0x10000);
        const bool alt = keys_down_.count(0x38) || keys_down_.count(0x38 | 0x10000);
        if (ctrl && alt) {
          vm_grab_hint_ = false;
          log::Info("收到 Ctrl+Alt：VMware 已释放鼠标，回到桌面模式");
        }
      }
      break;
    }
    case wire::InputKind::MouseMoveAbs:
    case wire::InputKind::MouseMoveVirt: {
      const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
      const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
      const int tw = target_.right - target_.left, th = target_.bottom - target_.top;
      double px, py;
      if (m.kind == wire::InputKind::MouseMoveVirt) {
        // 分屏拖动跨窗口：控制端已经换算成虚拟桌面像素（可能落在别的屏幕上）
        px = std::clamp<double>(m.x, vx, vx + vw - 1);
        py = std::clamp<double>(m.y, vy, vy + vh - 1);
      } else {
        // 归一化坐标 → 被采集屏幕像素 → 虚拟桌面归一化坐标
        px = target_.left + m.x / 65535.0 * (tw - 1);
        py = target_.top + m.y / 65535.0 * (th - 1);
      }
      in.type = INPUT_MOUSE;
      in.mi.dx = static_cast<LONG>((px - vx) * 65535.0 / (vw - 1) + 0.5);
      in.mi.dy = static_cast<LONG>((py - vy) * 65535.0 / (vh - 1) + 0.5);
      in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
      counts_.moves++;
      // 有的前台程序会抓住鼠标（实机：窗口全隐藏后前台落到 VMware Workstation，光标卡死不动）。
      // 上一次的目标位置连续几次没生效就处理（见 OnMoveBlocked）。
      // 游戏隐藏/锁住光标时不检测：游戏本来就会把光标拉回中心，不是被拦
      if (have_last_target_ && !captured_) {
        POINT cur{};
        GetCursorPos(&cur);
        if (std::abs(cur.x - last_target_.x) > 2 || std::abs(cur.y - last_target_.y) > 2) {
          if (++move_misses_ >= 5) {
            OnMoveBlocked();
            move_misses_ = 0;
          }
        } else {
          move_misses_ = 0;
        }
      }
      Send(&in, 1);
      last_target_ = {static_cast<LONG>(px + 0.5), static_cast<LONG>(py + 0.5)};
      have_last_target_ = true;
      if (dragging_) {
        // 诊断「跨屏拖窗口松手被贴边分屏」：记下拖动中离所在屏幕边缘最近的距离（实验：只有正好贴在边上那 1 像素才会分屏）
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromPoint(last_target_, MONITOR_DEFAULTTONEAREST), &mi)) {
          const RECT& r = mi.rcMonitor;
          const LONG d = std::min({last_target_.x - r.left, r.right - 1 - last_target_.x, last_target_.y - r.top,
                                   r.bottom - 1 - last_target_.y});
          if (d < drag_min_edge_) {
            drag_min_edge_ = d;
            drag_min_pt_ = last_target_;
          }
        }
      }
      break;
    }
    case wire::InputKind::MouseMoveRel:
      // 游戏模式：控制端发的是鼠标原始计数。游戏读原始输入（Raw Input）拿到的就是这个值，
      // 手感与在本机用同一只鼠标一致（桌面光标会额外受 Windows 指针速度/加速影响，游戏不受）
      in.type = INPUT_MOUSE;
      in.mi.dx = m.x;
      in.mi.dy = m.y;
      in.mi.dwFlags = MOUSEEVENTF_MOVE;
      counts_.rel_moves++;
      have_last_target_ = false;
      Send(&in, 1);
      break;
    case wire::InputKind::MouseButton: {
      bool down = (m.flags & 1) != 0;
      DWORD data = 0;
      in.type = INPUT_MOUSE;
      in.mi.dwFlags = ButtonFlag(m.button, down, &data);
      in.mi.mouseData = data;
      counts_.buttons++;
      // 点在 VMware 窗口内部：拦下不发。VMware 不接受模拟点击，却会因此抓住鼠标，抓住后里外都点不了
      // （内部版本 15 实测）。标题栏、最小化/关闭这些 Windows 自己处理的部分照常
      if (down) {
        POINT cur{};
        GetCursorPos(&cur);
        if (!SelfElevated() && IsVmwareClientArea(cur)) {  // 系统服务运行时不拦：UIPI 不再挡，VMware 能操作
          blocked_buttons_.insert(m.button);
          if (vm_block_logs_++ < 5) {
            log::Warn("点击落在 VMware 窗口内部 ({},{})，已拦下：VMware 的虚拟机画面是系统级权限，被控端不是系统服务时"
                      "点不进去，点了只会让它抓住鼠标。要操作 VMware，被控端请勾「以管理员身份运行」（会以系统服务方式运行）",
                      cur.x, cur.y);
            LogClickTarget();  // 被拦的点击也记诊断：看虚拟机画面那块子窗口属于哪个进程、什么权限
          }
          break;
        }
      } else if (blocked_buttons_.erase(m.button)) {
        break;  // 对应的按下被拦了，松开也不发
      }
      if (down)
        buttons_down_.insert(m.button);
      else
        buttons_down_.erase(m.button);
      Send(&in, 1);
      if (down) LogClickTarget();
      if (m.button == wire::MouseBtn::Left) {
        POINT cur{};
        GetCursorPos(&cur);
        if (down) {
          dragging_ = true;
          ++drag_gen_;
          drag_start_ = cur;
          drag_min_edge_ = LONG_MAX;
        } else if (dragging_) {
          dragging_ = false;
          if (std::abs(cur.x - drag_start_.x) + std::abs(cur.y - drag_start_.y) > 100 && drag_logs_++ < 30)
            log::Info("拖动诊断：起点 ({},{}) 终点 ({},{})，拖动中离屏幕边缘最近 {} 像素（在 ({},{})）{}", drag_start_.x,
                      drag_start_.y, cur.x, cur.y, drag_min_edge_, drag_min_pt_.x, drag_min_pt_.y,
                      drag_min_edge_ <= 0 ? "  ← 碰到了屏幕边，可能触发贴边分屏" : "");
        }
      }
      break;
    }
    case wire::InputKind::MouseWheel:
      in.type = INPUT_MOUSE;
      in.mi.dwFlags = (m.flags & 1) ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
      in.mi.mouseData = static_cast<DWORD>(m.delta);
      counts_.wheels++;
      Send(&in, 1);
      break;
    case wire::InputKind::ReleaseAll:
      ReleaseAll();
      break;
    default:
      break;
  }
}

void SendInputInjector::ReleaseAll() {
  for (uint32_t k : std::set<uint32_t>(keys_down_)) {
    wire::InputMsg m{};
    m.kind = wire::InputKind::KeyUp;
    m.scancode = static_cast<uint16_t>(k & 0xFFFF);
    m.flags = (k & 0x10000) ? 1 : 0;
    Inject(m);
  }
  for (wire::MouseBtn b : std::set<wire::MouseBtn>(buttons_down_)) {
    wire::InputMsg m{};
    m.kind = wire::InputKind::MouseButton;
    m.button = b;
    m.flags = 0;
    Inject(m);
  }
}

}  // namespace rc::host
