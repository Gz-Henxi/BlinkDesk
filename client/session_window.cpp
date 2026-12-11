#include "client/session_window.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <utility>
#include <vector>

#include "common/hotkeys.h"
#include "common/log.h"
#include "common/ui_dialog.h"

namespace rc::client {

namespace {

SessionCallbacks* g_cb = nullptr;
HWND g_hwnd = nullptr;
HHOOK g_kb_hook = nullptr;
bool g_ctrl = false, g_alt = false, g_shift = false, g_win = false;
hotkeys::Table g_keys;               // 快捷键
bool g_close_after_handoff = false;
ULONGLONG g_takeover_ms = 0;  // 接手开始的时刻（诊断切屏用时） // 关掉正在看的屏：先把位置交给旁边的标签，对方露面后自己再关
int g_last_x = -1, g_last_y = -1;
WINDOWPLACEMENT g_prev_place{sizeof(WINDOWPLACEMENT)};
bool g_fit = true;                // 画面：适应窗口。工具条不再给「原始大小」，一直是 true
float g_pan_x = 0.5f, g_pan_y = 0.5f;  // 原始大小且画面比窗口大时，看画面的哪一部分（跟着鼠标）
bool g_placed_by_tab = false;     // 窗口位置是从别的标签接过来的：之后不再按画面自动调大小
bool g_tracking_leave = false;    // 已登记 WM_MOUSELEAVE（鼠标离开时收掉按钮悬停）
constexpr UINT kMsgActivateTab = WM_APP + 16;  // wParam = 要切到第几块屏（钩子里不能直接跨进程发消息，先投给自己）
// 内部版本 33
constexpr UINT kMsgActivateTabPos = WM_APP + 17;  // wParam = 本窗口标签栏里的第几个标签（Ctrl+Alt+数字）
constexpr UINT kMsgReveal = WM_APP + 18;          // 渲染线程：接手后第一帧新画面已画好，可以露面了
constexpr UINT kMsgHandedOff = WM_APP + 19;       // 接手的窗口已经露面（wParam = 它）：自己藏起来
constexpr UINT kMsgJoinDock = WM_APP + 20;        // wParam = 窗口组号：并进那一组的标签栏
constexpr UINT kMsgRelayout = WM_APP + 21;        // 标签有增减：重排标签栏
constexpr UINT kMsgAddScreenReq = WM_APP + 23;
constexpr UINT kMsgCloseScreen = WM_APP + 25;     // 关掉这块屏（点了它标签上的 ×）
// 关掉的实体屏从「+」菜单开回来
constexpr UINT kMsgReopen = WM_APP + 26;          // 发给关掉后藏着的第 1 块屏：wParam = 并进哪个窗口组，重新挂上标签
constexpr UINT kMsgReopenScreen = WM_APP + 27;    // 发给第 1 块屏的窗口：wParam = 窗口组号，lParam = 第几块屏（进程已退出，重新起） // 发给第 1 块屏的窗口：wParam = 窗口组号，lParam = 宽 | 高<<16 | 刷新率<<32
constexpr UINT kMsgAudioState = WM_APP + 28;      // wParam = 音量，lParam = 静音：声音设置变了，大家一起更新按钮
int g_volume = 100;                               // 声音音量 0～100（只影响本机播放）
bool g_muted = false;
bool g_host_mute = false;                         // 对方电脑不出声、我这边照样听（记在 settings.ini）
bool g_privacy = false;                           // 隐私屏开着（每次连接都从关开始）
int g_move_kind = 0;                              // 系统拖动 / 缩放窗口中：1 = 拖动，2 = 缩放

// 按住标签：没拖出标签栏就是点击；拖出去就把那块屏变成单独的窗口，跟着鼠标走，松手落在别的窗口标签栏上就并进去
struct TabDrag {
  bool active = false, torn = false;
  int idx = -1;        // 按住的是第几块屏
  POINT start{};
  HWND win = nullptr;  // 拖出来的那个窗口（可能是自己）
  POINT off{};         // 鼠标相对那个窗口左上角的位置
};
TabDrag g_drag;
void RequestAddScreen(HWND h);
void CloseTab(HWND h, int idx);

// ---- 游戏模式（相对鼠标）----
// 被控端前台程序隐藏/锁住光标（游戏）时自动进入；Ctrl+Alt+G 手动翻转当前模式（被控端状态一变就恢复自动）。
// 进入后：本机光标隐藏并锁在窗口客户区，用 Raw Input 读鼠标原始计数发给被控端，手感与本机一致。
bool g_host_captured = false;
bool g_flip = false;

void Send(const wire::InputMsg& m);

bool Relative() { return g_host_captured != g_flip; }

// 被控端当前的光标形状（CursorShape 消息），换成本机对应的系统光标
wire::CursorKind g_host_shape = wire::CursorKind::Arrow;
HCURSOR HostShapeCursor() {
  static const LPCWSTR kIds[] = {IDC_ARROW,  IDC_IBEAM,    IDC_WAIT,     IDC_CROSS,   IDC_HAND,
                                 IDC_SIZEWE, IDC_SIZENS,   IDC_SIZENWSE, IDC_SIZENESW, IDC_SIZEALL,
                                 IDC_NO,     IDC_APPSTARTING, IDC_HELP,  IDC_UPARROW};
  const size_t i = static_cast<size_t>(g_host_shape);
  return LoadCursorW(nullptr, i < std::size(kIds) ? kIds[i] : IDC_ARROW);
}

// 本窗口加的光标锁定。ClipCursor 是全系统共用的：分屏时另一个窗口（另一个进程）不在游戏模式，
// 以前它一收到状态就 ClipCursor(nullptr)，把这边的锁定解掉了，本机光标随即跑到另一块屏上
// （用户：游戏模式下左右甩鼠标会飞出屏幕、点到外面的东西）。现在只解自己加的锁
bool g_clip_owned = false;
RECT g_clip_rect{};

void ReleaseOwnClip() {
  if (!g_clip_owned) return;
  RECT cur{};
  if (GetClipCursor(&cur) && EqualRect(&cur, &g_clip_rect)) ClipCursor(nullptr);
  g_clip_owned = false;
}

void ApplyMouseMode() {
  if (!g_hwnd) return;
  const bool on = Relative() && GetForegroundWindow() == g_hwnd && !IsIconic(g_hwnd);
  if (on) {
    RECT r;
    GetClientRect(g_hwnd, &r);
    MapWindowPoints(g_hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
    RECT cur{};
    if (!g_clip_owned || !GetClipCursor(&cur) || !EqualRect(&cur, &r)) ClipCursor(&r);
    g_clip_owned = true;
    g_clip_rect = r;
    SetCursor(nullptr);
  } else {
    ReleaseOwnClip();
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
  }
}

void SendRelMove(LONG dx, LONG dy) {
  wire::InputMsg m{};
  m.kind = wire::InputKind::MouseMoveRel;
  m.x = dx;
  m.y = dy;
  Send(m);
}

void Send(const wire::InputMsg& m) {
  if (g_cb && g_cb->input_enabled && g_cb->send_input) g_cb->send_input(m);
}

void ReleaseAll() {
  wire::InputMsg m{};
  m.kind = wire::InputKind::ReleaseAll;
  Send(m);
  g_ctrl = g_alt = g_shift = false;
}

bool InjectedByUs() { return static_cast<uintptr_t>(GetMessageExtraInfo()) == wire::kInjectedMagic; }

// 客户区坐标 → 画面归一化坐标 0..65535；不在画面内返回 false
bool MapToVideo(int x, int y, int32_t* nx, int32_t* ny) {
  RECT r = g_cb && g_cb->video_rect ? g_cb->video_rect() : RECT{};
  int w = r.right - r.left, h = r.bottom - r.top;
  if (w <= 1 || h <= 1) return false;
  x = std::clamp(x, static_cast<int>(r.left), static_cast<int>(r.right) - 1);
  y = std::clamp(y, static_cast<int>(r.top), static_cast<int>(r.bottom) - 1);
  *nx = static_cast<int32_t>((x - r.left) * 65535LL / (w - 1));
  *ny = static_cast<int32_t>((y - r.top) * 65535LL / (h - 1));
  return true;
}

void SendMove(int x, int y) {
  wire::InputMsg m{};
  if (!MapToVideo(x, y, &m.x, &m.y)) return;
  if (m.x == g_last_x && m.y == g_last_y) return;
  g_last_x = m.x;
  g_last_y = m.y;
  m.kind = wire::InputKind::MouseMoveAbs;
  Send(m);
}

// ---- 分屏拖动跨窗口 ----
// 每个分屏窗口把「我这一路是被控端虚拟桌面上的哪块」和「我的画面在本机桌面上的位置」挂在窗口属性上。
// 按住拖动时鼠标被锁在当前窗口（SetCapture），光标跑到别的分屏窗口上时，按那个窗口的映射换算成
// 被控端虚拟桌面坐标发出去 —— 操作逻辑跟着本机的屏幕布局走，不用迁就被控端的上下/左右排列
// （用户：控制端左右屏、被控端上下屏，左屏往右拖只会撞墙）
constexpr wchar_t kWndClass[] = L"RcSessionWindow";
const wchar_t* const kPropNames[8] = {L"rc.sl", L"rc.st", L"rc.sr", L"rc.sb", L"rc.vl", L"rc.vt", L"rc.vr", L"rc.vb"};
RECT g_host_screen{};  // 本窗口这一路在被控端虚拟桌面上的位置（来自 HelloAck；旧被控端为空）
constexpr LONG kDragEdgeMargin = 8;  // 拖动时被控端光标离屏幕边缘至少这么多像素（防 Windows 贴边分屏）

void SetRectProps(HWND h, int first, const RECT& r) {
  const LONG v[4] = {r.left, r.top, r.right, r.bottom};
  for (int i = 0; i < 4; ++i) SetPropW(h, kPropNames[first + i], reinterpret_cast<HANDLE>(static_cast<INT_PTR>(v[i])));
}

bool GetRectProps(HWND h, int first, RECT* r) {
  LONG v[4];
  for (int i = 0; i < 4; ++i) v[i] = static_cast<LONG>(reinterpret_cast<INT_PTR>(GetPropW(h, kPropNames[first + i])));
  *r = {v[0], v[1], v[2], v[3]};
  return r->right > r->left && r->bottom > r->top;
}

// 定时把自己画面的本机屏幕坐标挂到属性上（窗口移动、缩放、全屏都会变）
void PublishVideoRect(HWND h) {
  RECT v = g_cb && g_cb->video_rect ? g_cb->video_rect() : RECT{};
  MapWindowPoints(h, nullptr, reinterpret_cast<POINT*>(&v), 2);
  SetRectProps(h, 4, v);
}

// 本机屏幕坐标 pt 落在别的分屏窗口的画面上 → 换算成被控端虚拟桌面像素
bool MapToOtherScreen(HWND self, POINT pt, POINT* host_px) {
  for (HWND w = FindWindowExW(nullptr, nullptr, kWndClass, nullptr); w;
       w = FindWindowExW(nullptr, w, kWndClass, nullptr)) {
    if (w == self || !IsWindowVisible(w)) continue;
    RECT hs, vr;
    if (!GetRectProps(w, 0, &hs) || !GetRectProps(w, 4, &vr) || !PtInRect(&vr, pt)) continue;
    host_px->x = hs.left + static_cast<LONG>((pt.x - vr.left) * static_cast<LONGLONG>(hs.right - hs.left) / (vr.right - vr.left));
    host_px->y = hs.top + static_cast<LONG>((pt.y - vr.top) * static_cast<LONGLONG>(hs.bottom - hs.top) / (vr.bottom - vr.top));
    host_px->x = std::clamp<LONG>(host_px->x, hs.left + kDragEdgeMargin, hs.right - 1 - kDragEdgeMargin);
    host_px->y = std::clamp<LONG>(host_px->y, hs.top + kDragEdgeMargin, hs.bottom - 1 - kDragEdgeMargin);
    return true;
  }
  return false;
}

// 拖动中的移动：在自己画面里照常；跑到别的分屏窗口上就发虚拟桌面坐标；都不是就贴边
void SendDragMove(HWND h, int cx, int cy) {
  RECT own = g_cb && g_cb->video_rect ? g_cb->video_rect() : RECT{};
  POINT local{cx, cy};
  if (!PtInRect(&own, local)) {
    POINT scr = local, hp{};
    ClientToScreen(h, &scr);
    if (MapToOtherScreen(h, scr, &hp)) {
      wire::InputMsg m{};
      m.kind = wire::InputKind::MouseMoveVirt;
      m.x = hp.x;
      m.y = hp.y;
      Send(m);
      g_last_x = g_last_y = -1;  // 回到自己画面时一定重发一次绝对坐标
      return;
    }
  }
  // 在自己画面里（或两个窗口之间的缝隙）：离屏幕边缘留几个像素，被控端光标碰不到边，
  // Windows 就不会在松手时把窗口贴边分屏（用户反馈：跨屏拖窗口松手会变成左半屏/右半屏）
  wire::InputMsg m{};
  if (!MapToVideo(cx, cy, &m.x, &m.y)) return;
  const LONG hw = g_host_screen.right > g_host_screen.left ? g_host_screen.right - g_host_screen.left : 1920;
  const LONG hh = g_host_screen.bottom > g_host_screen.top ? g_host_screen.bottom - g_host_screen.top : 1080;
  const int32_t mx = kDragEdgeMargin * 65535 / hw, my = kDragEdgeMargin * 65535 / hh;
  m.x = std::clamp<int32_t>(m.x, mx, 65535 - mx);
  m.y = std::clamp<int32_t>(m.y, my, 65535 - my);
  if (m.x == g_last_x && m.y == g_last_y) return;
  g_last_x = m.x;
  g_last_y = m.y;
  m.kind = wire::InputKind::MouseMoveAbs;
  Send(m);
}

void SendButton(wire::MouseBtn b, bool down) {
  wire::InputMsg m{};
  m.kind = wire::InputKind::MouseButton;
  m.button = b;
  m.flags = down ? 1 : 0;
  Send(m);
}

// 窗口客户区调成和画面一样大（1:1 不缩放，文字才清晰）；本屏放不下就最大化，全屏时不动
void FitToVideo(HWND h, int vw, int vh) {
  if (vw <= 0 || vh <= 0) return;
  if (!IsWindowVisible(h) || g_placed_by_tab) return;  // 没选中的标签不动；从别的标签接过来的保持原位置大小
  // 只在第一次连上时调一次。以前断线重连也会把窗口改回 1:1、居中，看起来像窗口突然缩小 / 跳走（用户）
  static bool fitted = false;
  if (fitted) return;
  fitted = true;
  LONG style = GetWindowLongW(h, GWL_STYLE);
  if (!(style & WS_OVERLAPPEDWINDOW)) return;
  MONITORINFO mi{sizeof(mi)};
  if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return;
  RECT r{0, 0, vw, vh + DockedBarHeight(h)};  // 上面还有一条常驻标签栏
  AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(h));
  r.top = 0;  // 没有系统标题栏了，客户区顶到窗口最上沿（只剩左右下边框）
  const int ww = r.right - r.left, wh = r.bottom - r.top;
  const RECT& wa = mi.rcWork;
  if (ww > wa.right - wa.left || wh > wa.bottom - wa.top) {
    ShowWindow(h, SW_MAXIMIZE);
    log::Info("画面 {}x{} 比本机工作区大，窗口已最大化（按 Ctrl+Alt+F 全屏可看到更多）", vw, vh);
    return;
  }
  ShowWindow(h, SW_RESTORE);
  SetWindowPos(h, nullptr, wa.left + (wa.right - wa.left - ww) / 2, wa.top + (wa.bottom - wa.top - wh) / 2, ww, wh,
               SWP_NOZORDER | SWP_NOACTIVATE);
  log::Info("窗口客户区调为 {}x{}（与画面 1:1）", vw, vh);
}

// ---- 窗口组----
// 一次连接里每块屏各是一个 rc-client 进程、一个窗口。窗口属性：
// rc.grp = 这次连接（第 1 块屏进程的 PID） rc.idx = 第几块屏 + 1
// rc.dock = 窗口组号：标签栏里排在一起的窗口组号相同；拖出去的自成一组（组号 = 它自己的句柄）
// rc.virt = 第几块「+」加的虚拟屏（物理屏为 0）
// 同一组里同一时间只显示一个窗口，其余藏着、暂停传输
DWORD PropU(HWND w, const wchar_t* n) { return static_cast<DWORD>(reinterpret_cast<INT_PTR>(GetPropW(w, n))); }
void SetPropU(HWND w, const wchar_t* n, DWORD v) { SetPropW(w, n, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(v))); }
DWORD DockOf(HWND w) { return PropU(w, L"rc.dock"); }
int IdxOf(HWND w) { return static_cast<int>(PropU(w, L"rc.idx")) - 1; }
DWORD SelfDock(HWND w) { return static_cast<DWORD>(reinterpret_cast<UINT_PTR>(w)); }

// 这次连接的所有窗口（含自己，含藏着的）
std::vector<HWND> GroupWindows(HWND self) {
  std::vector<HWND> v;
  if (!g_cb) return v;
  for (HWND w = FindWindowExW(nullptr, nullptr, kWndClass, nullptr); w; w = FindWindowExW(nullptr, w, kWndClass, nullptr))
    if (w == self || PropU(w, L"rc.grp") == g_cb->group) v.push_back(w);
  return v;
}

// 一个窗口组的标签（按第几块屏排序）
std::vector<HWND> DockTabs(HWND self, DWORD dock) {
  std::vector<HWND> v;
  for (HWND w : GroupWindows(self))
    if (DockOf(w) == dock && !PropU(w, L"rc.closed")) v.push_back(w);
  std::sort(v.begin(), v.end(), [](HWND a, HWND b) { return IdxOf(a) < IdxOf(b); });
  return v;
}

void BroadcastRelayout(HWND self) {
  for (HWND w : GroupWindows(self)) PostMessageW(w, kMsgRelayout, 0, 0);
}

// ---- 顶部工具条----
// 鼠标移到窗口最上沿就出现（刚打开时也先亮 4 秒，让人知道有它），离开后自动收起。
// 工具条上的点击只在本机处理，不发给被控端；游戏模式下光标锁在窗口里，工具条不出现（按 Ctrl+Alt+G 退出游戏模式）
Toolbar g_tb;
bool g_tb_swallow = false;    // 按下发生在工具条上：对应的松开也吞掉
// 从被控端拖文件出来：左键在画面上按着；这一下的编号；这一下已经问过被控端了
bool g_left_held = false;
uint32_t g_press = 0;
bool g_dragout_asked = false;
bool g_overlay_shown = true;  // 参数面板开关（和渲染器同步）

bool IsFullscreen(HWND h) { return (GetWindowLongW(h, GWL_STYLE) & WS_OVERLAPPEDWINDOW) == 0; }

int BarH(HWND h) { return static_cast<int>(34 * GetDpiForWindow(h) / 96.0f); }

void PushView() {
  if (g_cb && g_cb->set_view) g_cb->set_view(g_fit, g_pan_x, g_pan_y);
}

// 标签栏：左边「屏幕 1」「屏幕 2」…，当前这块高亮；右边 画面方式 / 游戏模式 / 参数 / 全屏 / 断开
void LayoutToolbar(HWND h) {
  const float s = GetDpiForWindow(h) / 96.0f;
  RECT cr;
  GetClientRect(h, &cr);
  const int bh = BarH(h);
  g_tb.docked = !IsFullscreen(h);
  g_tb.bar = {0, 0, cr.right, bh};
  const int pad = static_cast<int>(6 * s), gap = static_cast<int>(4 * s), y0 = static_cast<int>(4 * s), ih = bh - 2 * y0;
  auto text_w = [&](const std::wstring& t) {
    float w = 26 * s;
    for (wchar_t c : t) w += (c >= 0x2E80 ? 13.5f : 7.5f) * s;
    return static_cast<int>(w);
  };
  std::vector<std::pair<int, int>> hover_ids;  // (id, tab)
  for (auto& it : g_tb.items) if (it.hover) hover_ids.push_back({static_cast<int>(it.id), it.tab});
  auto was_hover = [&](const ToolbarItem& it) {
    return std::find(hover_ids.begin(), hover_ids.end(), std::pair<int, int>{static_cast<int>(it.id), it.tab}) != hover_ids.end();
  };
  g_tb.items.clear();
  // 标签 = 本窗口组里的屏
  std::vector<HWND> tabs = DockTabs(h, DockOf(h));
  if (tabs.empty()) tabs.push_back(h);
  int x = pad;
  for (HWND tw : tabs) {
    ToolbarItem it;
    it.id = ToolId::Tab;
    it.tab = tw == h && g_cb ? g_cb->screen_index : IdxOf(tw);
    const DWORD virt = tw == h && g_cb ? static_cast<DWORD>(g_cb->virtual_no) : PropU(tw, L"rc.virt");
    it.text = virt ? std::format(L"虚拟屏 {}", virt) : std::format(L"屏幕 {}", it.tab + 1);
    it.on = tw == h;
    // 只有一个标签时，按住它就是拖窗口（标题栏）；多个标签时按住可以拖出去
    it.clickable = !(it.on && tabs.size() == 1);
    it.has_close = tabs.size() > 1;  // 只剩一块屏时不给 ×（关窗口 = 断开）
    const int w = std::max(text_w(it.text), static_cast<int>(92 * s)) + (it.has_close ? static_cast<int>(16 * s) : 0);
    it.r = {x, y0, x + w, y0 + ih};
    if (it.has_close) {
      const int cs = static_cast<int>(18 * s), m = static_cast<int>(5 * s);
      it.close_r = {it.r.right - cs - m, y0 + (ih - cs) / 2, it.r.right - m, y0 + (ih - cs) / 2 + cs};
    }
    it.hover = was_hover(it);
    g_tb.items.push_back(it);
    x += w + gap;
  }
  {  // 「+」：让被控端新加一块虚拟屏（和本机这块显示器一样大）
    ToolbarItem it;
    it.id = ToolId::AddScreen;
    it.text = L"\xE710";
    it.icon = true;
    it.r = {x, y0, x + ih, y0 + ih};
    it.hover = was_hover(it);
    g_tb.items.push_back(it);
  }
  const bool rel = Relative();
  int rx = cr.right - pad;
  // 窗口模式：这条就是标题栏，最右边是 最小化 / 最大化（还原）/ 关闭，贴满整条高度。
  // 关闭 = 断开这次连接，所以窗口模式下不再单独放「断开」
  const bool windowed = !IsFullscreen(h);
  if (windowed) {
    const int cw = static_cast<int>(46 * s);
    struct Cap { ToolId id; const wchar_t* glyph; };
    const Cap caps[] = {{ToolId::CloseWin, L"\xE8BB"},
                        {ToolId::Maximize, IsZoomed(h) ? L"\xE923" : L"\xE922"},
                        {ToolId::Minimize, L"\xE921"}};
    int cx = cr.right;
    for (const auto& c : caps) {
      ToolbarItem it;
      it.id = c.id;
      it.text = c.glyph;
      it.icon = true;
      it.r = {cx - cw, 0, cx, bh};
      it.hover = was_hover(it);
      g_tb.items.push_back(it);
      cx -= cw;
    }
    rx = cx - static_cast<int>(10 * s);
  }
  struct Spec { ToolId id; std::wstring text; bool on, danger; };
  std::vector<Spec> specs = {
      {ToolId::Sound, g_muted ? std::wstring(L"声音：关") : std::format(L"声音 {}%", g_volume), !g_muted, false},
      {ToolId::Privacy, g_privacy ? L"隐私屏：开" : L"隐私屏：关", g_privacy, false},
      {ToolId::GameMode, rel ? L"游戏模式：开" : L"游戏模式：关", rel, false},
      {ToolId::Stats, L"参数", g_overlay_shown, false},
      {ToolId::Fullscreen, IsFullscreen(h) ? L"退出全屏" : L"全屏", false, false},
  };
  if (!windowed) specs.push_back({ToolId::Disconnect, L"断开", false, true});
  for (int i = static_cast<int>(specs.size()) - 1; i >= 0; --i) {
    const int w = text_w(specs[i].text);
    ToolbarItem it;
    it.id = specs[i].id;
    it.text = specs[i].text;
    it.on = specs[i].on;
    it.danger = specs[i].danger;
    it.r = {rx - w, y0, rx, y0 + ih};
    it.hover = was_hover(it);
    g_tb.items.push_back(it);
    rx -= w + gap;
  }
}

void PushToolbar() {
  if (g_cb && g_cb->set_toolbar) g_cb->set_toolbar(g_tb);
}

bool g_hide_armed = false;  // 收起计时已经在走（不要每动一下鼠标就重新计时，内部版本 33 之前会一直收不起来）

// 全屏时顶部正中的小把手：画出来 72×5，鼠标感应区更大一点（上下 14 像素、左右各多 16 像素）
void LayoutHandle(HWND h) {
  const float s = GetDpiForWindow(h) / 96.0f;
  RECT cr;
  GetClientRect(h, &cr);
  const int w = static_cast<int>(72 * s), hh = static_cast<int>(5 * s);
  const int x = (cr.right - w) / 2;
  g_tb.handle_r = {x, 0, x + w, hh};
}

bool OverHandle(HWND h, POINT pt) {
  if (!g_tb.handle || g_tb.visible) return false;
  const float s = GetDpiForWindow(h) / 96.0f;
  RECT zone = g_tb.handle_r;
  zone.left -= static_cast<LONG>(16 * s);
  zone.right += static_cast<LONG>(16 * s);
  zone.top = -1;
  zone.bottom = static_cast<LONG>(14 * s);
  return PtInRect(&zone, pt) != FALSE;
}

// 窗口模式下标签栏常驻（show 一律当 true）；全屏时收起，只留顶部正中的小把手
void ShowToolbar(HWND h, bool show) {
  if (!IsFullscreen(h)) show = true;
  if (show) LayoutToolbar(h);
  LayoutHandle(h);
  const bool want_handle = IsFullscreen(h) && !Relative();
  if (g_tb.visible == show && !show && g_tb.handle == want_handle) return;
  g_tb.visible = show;
  g_tb.handle = want_handle;
  if (show) g_tb.handle_hover = false;
  if (!show) {
    for (auto& it : g_tb.items) it.hover = false;
    KillTimer(h, 3);
    g_hide_armed = false;
  }
  PushToolbar();
}

bool OverToolbar(POINT pt) { return g_tb.visible && PtInRect(&g_tb.bar, pt); }

// 鼠标在工具条上移动：更新悬停高亮。返回 true 表示鼠标在工具条上（这次移动不发给被控端）
bool ToolbarMouseMove(HWND h, POINT pt) {
  if (Relative()) return false;
  const float s = GetDpiForWindow(h) / 96.0f;
  if (!g_tb.visible) {
    // 全屏：只有停在把手上 0.3 秒才展开（碰到最上沿其它地方不弹）
    const bool over = OverHandle(h, pt) && GetCapture() != h;
    if (over != g_tb.handle_hover) {
      g_tb.handle_hover = over;
      PushToolbar();
      if (over) SetTimer(h, 6, 300, nullptr);
      else KillTimer(h, 6);
    }
    return false;
  }
  bool changed = false;
  for (auto& it : g_tb.items) {
    const bool hv = PtInRect(&it.r, pt) != FALSE;
    if (hv != it.hover) {
      it.hover = hv;
      changed = true;
    }
    const bool ch = it.has_close && PtInRect(&it.close_r, pt) != FALSE;
    if (ch != it.close_hover) {
      it.close_hover = ch;
      changed = true;
    }
  }
  if (changed) PushToolbar();
  RECT keep = g_tb.bar;
  keep.bottom += static_cast<LONG>(10 * s);  // 原来下方多留 30 像素、左右 40，收得慢
  if (PtInRect(&keep, pt) || !IsFullscreen(h)) {
    KillTimer(h, 3);
    g_hide_armed = false;
  } else if (!g_hide_armed) {
    SetTimer(h, 3, 300, nullptr);  // 离开 0.3 秒收起；计时只起一次，鼠标继续动也不重新算
    g_hide_armed = true;
  }
  return OverToolbar(pt);
}

void ClearToolbarHover() {
  bool changed = false;
  for (auto& it : g_tb.items) {
    changed |= it.hover || it.close_hover;
    it.hover = false;
    it.close_hover = false;
  }
  if (changed) PushToolbar();
}

// ---- 自绘标题栏----
// 窗口模式下去掉系统标题栏，标签栏顶到窗口最上沿当标题栏用（和 Edge 一样）：
// 空白处和当前标签可以拖动窗口、双击最大化；左右下边框照旧由系统处理缩放，上边框几个像素自己判断
int TopResizeBand(HWND h) {
  const UINT dpi = GetDpiForWindow(h);
  return GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

LRESULT CaptionHitTest(HWND h, POINT scr) {
  POINT pt = scr;
  ScreenToClient(h, &pt);
  RECT cr;
  GetClientRect(h, &cr);
  if (!IsZoomed(h) && pt.y >= 0 && pt.y < TopResizeBand(h)) {
    const int corner = static_cast<int>(16 * GetDpiForWindow(h) / 96.0f);
    if (pt.x < corner) return HTTOPLEFT;
    if (pt.x >= cr.right - corner) return HTTOPRIGHT;
    return HTTOP;
  }
  if (pt.y < 0 || pt.y >= BarH(h)) return HTCLIENT;
  if (Relative()) return HTCLIENT;  // 游戏模式：光标锁在画面里，标题栏不当拖动区
  for (const auto& it : g_tb.items)
    if (it.clickable && PtInRect(&it.r, pt)) return HTCLIENT;  // 按钮、其它标签：自己处理点击
  return HTCAPTION;  // 空白处、当前标签：拖动窗口 / 双击最大化
}

// ---- 远程声音----
// 音量 / 静音存在 settings.ini [audio]；任何一个窗口改了都广播给这次连接的所有窗口（按钮文字一起变），
// 第 1 块屏的进程据此调播放器，静音时还会告诉被控端别发声音
void SetAudio(HWND h, int volume, bool muted, bool host_mute = g_host_mute) {
  volume = std::clamp(volume, 0, 100);
  const std::wstring path = hotkeys::SettingsPath();
  WritePrivateProfileStringW(L"audio", L"volume", std::to_wstring(volume).c_str(), path.c_str());
  WritePrivateProfileStringW(L"audio", L"muted", muted ? L"1" : L"0", path.c_str());
  WritePrivateProfileStringW(L"audio", L"host_mute", host_mute ? L"1" : L"0", path.c_str());
  for (HWND w : GroupWindows(h))
    PostMessageW(w, kMsgAudioState, static_cast<WPARAM>(volume), (muted ? 1 : 0) | (host_mute ? 2 : 0));
}

// 点「声音」：弹菜单，静音开关 + 几档音量
void ShowSoundMenu(HWND h) {
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (g_muted ? MF_CHECKED : 0), 1, L"静音");
  AppendMenuW(m, MF_STRING | (g_host_mute ? MF_CHECKED : 0), 3, L"对方电脑不出声，我这边照样听");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  for (int v : {100, 80, 60, 40, 20})
    AppendMenuW(m, MF_STRING | (!g_muted && g_volume == v ? MF_CHECKED : 0), 100 + v, std::format(L"音量 {}%", v).c_str());
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | MF_GRAYED, 2, L"在按钮上滚动滚轮可细调");
  POINT pt;
  GetCursorPos(&pt);
  for (const auto& it : g_tb.items)
    if (it.id == ToolId::Sound) {  // 菜单从按钮正下方弹出
      pt = {it.r.left, it.r.bottom};
      ClientToScreen(h, &pt);
    }
  SetForegroundWindow(h);
  const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
  DestroyMenu(m);
  if (cmd == 1) {
    SetAudio(h, g_volume, !g_muted);
    log::Info("声音：{}", g_muted ? "取消静音" : "静音");
  } else if (cmd == 3) {
    SetAudio(h, g_volume, g_muted, !g_host_mute);
    log::Info("声音：对方电脑{}", g_host_mute ? "恢复出声" : "不出声（我这边照样听）");
  } else if (cmd >= 100) {
    SetAudio(h, cmd - 100, false);
    log::Info("声音：音量 {}%", cmd - 100);
  }
}

void ToolbarClick(HWND h, POINT pt) {
  for (const auto& it : g_tb.items) {
    if (!it.clickable || !PtInRect(&it.r, pt)) continue;
    switch (it.id) {
      case ToolId::Tab:
        if (it.has_close && PtInRect(&it.close_r, pt)) {  // 标签上的 ×：关掉这块屏
          const int idx = it.tab;
          ClearToolbarHover();
          CloseTab(h, idx);
          return;
        }
        // 按下先不切：松手时没拖出去才算点击
        g_drag = {};
        g_drag.active = true;
        g_drag.idx = it.tab;
        GetCursorPos(&g_drag.start);
        SetCapture(h);
        return;
      case ToolId::AddScreen:
        RequestAddScreen(h);
        return;
      case ToolId::Sound:
        ShowSoundMenu(h);
        return;
      case ToolId::Privacy:
        SetPrivacy(h, !g_privacy);
        log::Info("工具条：隐私屏 → {}", !g_privacy ? "开" : "关");
        return;
      case ToolId::GameMode:
        g_flip = !g_flip;
        ApplyMouseMode();
        log::Info("工具条切换鼠标模式 → {}", Relative() ? "游戏模式（相对）" : "桌面模式（绝对）");
        if (Relative()) {  // 光标锁进窗口了，工具条收起
          ShowToolbar(h, false);
          return;
        }
        break;
      case ToolId::Stats:
        g_overlay_shown = !g_overlay_shown;
        if (g_cb && g_cb->on_toggle_overlay) g_cb->on_toggle_overlay();
        break;
      case ToolId::Fullscreen:
        ToggleFullscreen(h);
        break;
      case ToolId::Disconnect:
        PostMessageW(h, kMsgDisconnectAll, 0, 0);
        return;
      case ToolId::CloseWin:
        PostMessageW(h, WM_CLOSE, 0, 0);
        return;
      case ToolId::Minimize:
        ClearToolbarHover();
        ShowWindow(h, SW_MINIMIZE);
        return;
      case ToolId::Maximize:
        ClearToolbarHover();
        ShowWindow(h, IsZoomed(h) ? SW_RESTORE : SW_MAXIMIZE);
        return;
      default:
        break;
    }
    LayoutToolbar(h);
    PushToolbar();
    return;
  }
}
// 原始大小：画面比窗口大时，看哪一部分跟着鼠标走（鼠标在窗口左边缘 = 看画面最左边，右边缘 = 最右边）
void UpdatePan(HWND h, POINT pt) {
  RECT cr;
  GetClientRect(h, &cr);
  const int top = g_tb.docked && g_tb.visible ? g_tb.bar.bottom : 0;
  const float aw = static_cast<float>(std::max<LONG>(2, cr.right)), ah = static_cast<float>(std::max<LONG>(2, cr.bottom - top));
  const float px = std::clamp(pt.x / (aw - 1), 0.0f, 1.0f), py = std::clamp((pt.y - top) / (ah - 1), 0.0f, 1.0f);
  if (std::abs(px - g_pan_x) < 0.0005f && std::abs(py - g_pan_y) < 0.0005f) return;
  g_pan_x = px;
  g_pan_y = py;
  PushView();
}

// ---- 标签页----
// 点标签 = 把位置、大小、全屏状态、画面方式交给那块屏的窗口（WM_COPYDATA）。
// 接手的窗口先在后台按原位置大小摆好、恢复这一路，等第一帧新画面画好了才露面，
// 露面后交出去的窗口再藏起来（以前是先藏后显示，还带系统的缩小 / 放大动画，看起来像窗口关了又开 —— 用户反馈）
constexpr ULONG_PTR kCopyTabHandoff = 0x52435442;  // 'RCTB'
constexpr ULONG_PTR kCopyTearOff = 0x5243544F;     // 'RCTO'
struct TabHandoff {
  WINDOWPLACEMENT place;
  int32_t fullscreen;
  int32_t fit;
  uint32_t source;      // 交出去的窗口（接手的露面后通知它藏起来）
  int32_t keep_source;  // 1：交出去的窗口不藏（它正被拖出去，自己成一个窗口）
};
struct TearOffMsg {
  RECT at;  // 拖出来的窗口放在哪（屏幕坐标）
  int32_t fit;
};

std::atomic<bool> g_reveal_armed{false};  // 接手中：渲染线程画好第一帧新画面就通知窗口线程露面
bool g_reveal_pending = false;
TabHandoff g_pending{};
ULONGLONG g_handoff_until = 0;  // 刚交出去、对方还没露面：这段时间不再响应切换

HWND FindGroupWindow(HWND self, int idx, bool same_dock) {
  for (HWND w : GroupWindows(self))
    if (w != self && IdxOf(w) == idx && !PropU(w, L"rc.closed") && (!same_dock || DockOf(w) == DockOf(self))) return w;
  return nullptr;
}

// 标签栏在屏幕上的位置（窗口模式、看得见的窗口才有）
bool BarScreenRect(HWND w, RECT* r) {
  if (!IsWindowVisible(w) || IsIconic(w) || IsFullscreen(w)) return false;
  RECT cr;
  GetClientRect(w, &cr);
  *r = {0, 0, cr.right, BarH(w)};
  MapWindowPoints(w, nullptr, reinterpret_cast<POINT*>(r), 2);
  InflateRect(r, 0, static_cast<int>(10 * GetDpiForWindow(w) / 96.0f));  // 上下各放宽一点，松手不用对得很准
  return true;
}

// 松手位置落在别的窗口组的标签栏上：返回那个窗口（拖回去合并）
HWND DropTarget(HWND self, POINT sp, DWORD exclude_dock) {
  for (HWND w : GroupWindows(self)) {
    if (DockOf(w) == exclude_dock) continue;
    RECT r;
    if (BarScreenRect(w, &r) && PtInRect(&r, sp)) return w;
  }
  return nullptr;
}

void HideSelf(HWND h) {
  ReleaseAll();
  g_last_x = g_last_y = -1;  // 切回来时第一下移动一定发出去
  ReleaseOwnClip();
  ShowWindow(h, SW_HIDE);
  if (g_cb && g_cb->on_shown) g_cb->on_shown(false);
}

// 把本窗口的位置大小交给 t。keep_source：自己不藏（拖出去时）
bool HandOff(HWND h, HWND t, bool keep_source) {
  TabHandoff th{};
  th.place.length = sizeof(th.place);
  th.fullscreen = IsFullscreen(h) ? 1 : 0;
  if (th.fullscreen) th.place = g_prev_place;
  else GetWindowPlacement(h, &th.place);
  th.place.length = sizeof(th.place);
  if (IsIconic(h) || th.place.showCmd == SW_SHOWMINIMIZED || th.place.showCmd == SW_MINIMIZE) th.place.showCmd = SW_SHOWNORMAL;
  if (IsZoomed(h)) th.place.showCmd = SW_SHOWMAXIMIZED;
  th.fit = g_fit ? 1 : 0;
  th.source = static_cast<uint32_t>(reinterpret_cast<UINT_PTR>(h));
  th.keep_source = keep_source ? 1 : 0;
  if (!keep_source) {  // 拖出去时不让它抢前台：鼠标还按在自己这边
    DWORD pid = 0;
    GetWindowThreadProcessId(t, &pid);
    AllowSetForegroundWindow(pid);
  }
  COPYDATASTRUCT cds{kCopyTabHandoff, sizeof(th), &th};
  DWORD_PTR res = 0;
  return SendMessageTimeoutW(t, WM_COPYDATA, reinterpret_cast<WPARAM>(h), reinterpret_cast<LPARAM>(&cds), SMTO_NORMAL, 2000,
                             &res) &&
         res == 1;
}

void ActivateTab(HWND h, int k) {
  if (!g_cb || k == g_cb->screen_index || k < 0 || !IsWindowVisible(h)) return;
  if (GetTickCount64() < g_handoff_until) return;
  HWND t = FindGroupWindow(h, k, true);
  if (!t) {
    log::Warn("标签：屏幕 {} 的窗口不在（这一路没连上或已关闭）", k + 1);
    return;
  }
  if (!HandOff(h, t, false)) {
    log::Warn("标签：切到屏幕 {} 失败（那个窗口没响应）", k + 1);
    return;
  }
  g_handoff_until = GetTickCount64() + 2500;
  log::Info("标签：切到屏幕 {}（等它画好第一帧再换过去）", k + 1);
}

// 去掉全屏 / 最大化状态（藏着的窗口直接改样式，不走系统的还原动画）
void MakeNormalStyle(HWND h) {
  LONG st = GetWindowLongW(h, GWL_STYLE);
  if (!(st & WS_OVERLAPPEDWINDOW)) st = (st & ~WS_POPUP) | WS_OVERLAPPEDWINDOW;
  st &= ~WS_MAXIMIZE;
  SetWindowLongW(h, GWL_STYLE, st);
}

// 接手：先在后台摆到对方的位置大小（交换链跟着变大小），恢复这一路，等第一帧新画面画好再露面
bool TakeOverTab(HWND h, const TabHandoff& th) {
  g_placed_by_tab = true;
  g_pending = th;
  g_reveal_pending = true;
  {
    if (IsWindowVisible(h)) {  // 拖出去的窗口并回来时它本来就显示着
      if (IsFullscreen(h)) ToggleFullscreen(h);
      if (IsZoomed(h)) ShowWindow(h, SW_RESTORE);
    } else {
      MakeNormalStyle(h);
    }
    RECT r = th.place.rcNormalPosition;
    if (th.fullscreen || th.place.showCmd == SW_SHOWMAXIMIZED) {
      // 最大化 / 全屏：先按那块显示器的大小摆好（窗口里的画面先按最终大小画）
      MONITORINFO mi{sizeof(mi)};
      HMONITOR mon = MonitorFromRect(&th.place.rcNormalPosition, MONITOR_DEFAULTTONEAREST);
      if (th.fullscreen) {
        HWND src = reinterpret_cast<HWND>(static_cast<UINT_PTR>(th.source));
        if (IsWindow(src)) mon = MonitorFromWindow(src, MONITOR_DEFAULTTONEAREST);
      }
      if (GetMonitorInfoW(mon, &mi)) {
        const int f = TopResizeBand(h);
        r = th.fullscreen ? mi.rcMonitor : RECT{mi.rcWork.left - f, mi.rcWork.top, mi.rcWork.right + f, mi.rcWork.bottom + f};
      }
    } else {
      // rcNormalPosition 是「工作区坐标」：任务栏在左边 / 上边时要换算成屏幕坐标
      HWND src = reinterpret_cast<HWND>(static_cast<UINT_PTR>(th.source));
      RECT wr;
      if (IsWindow(src) && GetWindowRect(src, &wr) && !IsZoomed(src)) r = wr;
    }
    SetWindowPos(h, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  }
  g_fit = th.fit != 0;
  PushView();
  if (g_cb && g_cb->on_shown) g_cb->on_shown(true);
  g_reveal_armed = true;
  g_takeover_ms = GetTickCount64();
  SetTimer(h, 5, 1500, nullptr);  // 1.5 秒还没画面（对方慢、还在连）也先露面
  return true;
}

void Reveal(HWND h) {
  if (!g_reveal_pending) return;
  g_reveal_pending = false;
  g_reveal_armed = false;
  KillTimer(h, 5);
  const TabHandoff th = g_pending;
  WINDOWPLACEMENT p = th.place;
  p.length = sizeof(p);
  // 普通大小：TakeOverTab 已经按屏幕坐标摆好了，直接显示；最大化：交给系统最大化（还原时回到对方原来的大小）
  if (th.fullscreen) {
    // 全屏：TakeOverTab 已经按那块显示器摆好了，直接换成全屏样式；退出全屏时回到交出去那个窗口全屏前的位置大小
    g_prev_place = th.place;
    g_prev_place.length = sizeof(g_prev_place);
    if (g_prev_place.showCmd != SW_SHOWMAXIMIZED) g_prev_place.showCmd = SW_SHOWNORMAL;
    RECT m;
    GetWindowRect(h, &m);
    const LONG st = GetWindowLongW(h, GWL_STYLE);
    SetWindowLongW(h, GWL_STYLE, (st & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
    SetWindowPos(h, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                 SWP_NOOWNERZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
  } else if (p.showCmd == SW_SHOWMAXIMIZED) {
    SetWindowPlacement(h, &p);
  } else if (!IsWindowVisible(h)) {
    ShowWindow(h, th.keep_source ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
  }
  ShowToolbar(h, true);
  if (IsFullscreen(h)) SetTimer(h, 4, 2000, nullptr);  // 全屏时标签栏先亮 2 秒
  if (!th.keep_source) {
    SetForegroundWindow(h);
    HWND src = reinterpret_cast<HWND>(static_cast<UINT_PTR>(th.source));
    if (IsWindow(src)) SendMessageTimeoutW(src, kMsgHandedOff, reinterpret_cast<WPARAM>(h), 0, SMTO_NORMAL, 1000, nullptr);
    SetForegroundWindow(h);
  }
  // 诊断窗口化切屏「像最小化了一下」——接手到露面用了多久、露面后自己是不是前台窗口
  log::Info("标签：显示屏幕 {}（接手到露面 {} ms，{}）", g_cb ? g_cb->screen_index + 1 : 0, GetTickCount64() - g_takeover_ms,
            GetForegroundWindow() == h ? "已在前台" : "没拿到前台");
}

// 被拖出去：自成一个窗口组，按给的位置显示（不抢焦点，拖的人还按着鼠标）
bool TearOffSelf(HWND h, const TearOffMsg& m) {
  SetPropU(h, L"rc.dock", SelfDock(h));
  g_placed_by_tab = true;
  g_reveal_pending = false;
  MakeNormalStyle(h);
  g_fit = m.fit != 0;
  PushView();
  SetWindowPos(h, HWND_TOP, m.at.left, m.at.top, m.at.right - m.at.left, m.at.bottom - m.at.top,
               SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
  if (g_cb && g_cb->on_shown) g_cb->on_shown(true);
  ShowToolbar(h, true);
  log::Info("标签：屏幕 {} 被拖成单独窗口", g_cb ? g_cb->screen_index + 1 : 0);
  return true;
}

// 窗口 w 所在的整组并进窗口 v 的那一组，并让 v 切到 w
void MergeInto(HWND self, HWND w, HWND v) {
  const DWORD from = DockOf(w), to = DockOf(v);
  for (HWND m : DockTabs(self, from)) {
    if (m == self) SetPropU(self, L"rc.dock", to);
    else SendMessageTimeoutW(m, kMsgJoinDock, to, 0, SMTO_NORMAL, 1000, nullptr);
  }
  AllowSetForegroundWindow(ASFW_ANY);
  PostMessageW(v, kMsgActivateTab, static_cast<WPARAM>(IdxOf(w)), 0);
  BroadcastRelayout(self);
  log::Info("标签：屏幕 {} 并回了另一个窗口", IdxOf(w) + 1);
}

// 按住标签往外拖：超出标签栏上下一段距离就拖出去
void TearOff(HWND h, POINT sp) {
  if (IsFullscreen(h) || !g_cb) return;
  const auto tabs = DockTabs(h, DockOf(h));
  if (tabs.size() < 2) return;
  auto it = std::find_if(tabs.begin(), tabs.end(), [&](HWND w) { return (w == h ? g_cb->screen_index : IdxOf(w)) == g_drag.idx; });
  if (it == tabs.end()) return;
  HWND w = *it;
  // 新窗口用本窗口还原时的大小
  RECT wr;
  GetWindowRect(h, &wr);
  int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
  if (IsZoomed(h)) {
    WINDOWPLACEMENT wp{sizeof(wp)};
    GetWindowPlacement(h, &wp);
    ww = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
    wh = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
  }
  const float s = GetDpiForWindow(h) / 96.0f;
  g_drag.off = {static_cast<LONG>(70 * s), BarH(h) / 2};
  const RECT at{sp.x - g_drag.off.x, sp.y - g_drag.off.y, sp.x - g_drag.off.x + ww, sp.y - g_drag.off.y + wh};
  if (w == h) {
    // 拖的是正在看的标签：旁边的标签接手原来的位置，自己跟着鼠标走
    HWND x = it + 1 != tabs.end() ? *(it + 1) : *(it - 1);
    if (!HandOff(h, x, true)) return;
    SetPropU(h, L"rc.dock", SelfDock(h));
    if (IsZoomed(h)) ShowWindow(h, SW_RESTORE);
    SetWindowPos(h, HWND_TOP, at.left, at.top, ww, wh, SWP_NOACTIVATE);
  } else {
    TearOffMsg m{at, g_fit ? 1 : 0};
    COPYDATASTRUCT cds{kCopyTearOff, sizeof(m), &m};
    DWORD_PTR res = 0;
    if (!SendMessageTimeoutW(w, WM_COPYDATA, reinterpret_cast<WPARAM>(h), reinterpret_cast<LPARAM>(&cds), SMTO_NORMAL, 2000,
                             &res) ||
        res != 1)
      return;
  }
  g_drag.torn = true;
  g_drag.win = w;
  BroadcastRelayout(h);
}

void TabDragMove(HWND h) {
  POINT sp;
  GetCursorPos(&sp);
  if (!g_drag.torn) {
    POINT cp = sp;
    ScreenToClient(h, &cp);
    RECT band = g_tb.bar;
    InflateRect(&band, 0, static_cast<int>(18 * GetDpiForWindow(h) / 96.0f));
    if (!PtInRect(&band, cp)) TearOff(h, sp);
    return;
  }
  if (IsWindow(g_drag.win))
    SetWindowPos(g_drag.win, HWND_TOP, sp.x - g_drag.off.x, sp.y - g_drag.off.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
}

void TabDragEnd(HWND h) {
  const TabDrag d = g_drag;
  g_drag = {};
  if (!d.torn) {  // 没拖出去：就是点了一下
    if (g_cb && d.idx != g_cb->screen_index) ActivateTab(h, d.idx);
    return;
  }
  if (!IsWindow(d.win)) return;
  POINT sp;
  GetCursorPos(&sp);
  if (HWND v = DropTarget(h, sp, DockOf(d.win))) {
    MergeInto(h, d.win, v);
    return;
  }
  SetForegroundWindow(d.win);
}

// ---- 关掉一块屏----
// 用户：窗口里的屏没法直接关，只能拖出来再点 ×。现在每个标签上有 ×，Ctrl+Alt+W 关正在看的那块。
// 第 1 块屏的进程管着其它屏的进程（作业对象，它退出其它屏全停），所以它只藏起来、暂停、去掉标签；
// 其它屏直接退出进程（「+」加的虚拟屏，被控端随之删掉）。全部关完 = 断开
void CloseSelf(HWND h) {
  log::Info("关掉屏幕 {}", g_cb ? g_cb->screen_index + 1 : 0);
  if (g_cb && g_cb->screen_index == 0) {
    SetPropU(h, L"rc.closed", 1);
    if (IsFullscreen(h)) ToggleFullscreen(h);
    HideSelf(h);
    BroadcastRelayout(h);
  } else {
    DestroyWindow(h);
  }
}

void CloseCurrentScreen(HWND h) {
  int live = 0;  // 这次连接里另外还开着几块屏
  for (HWND w : GroupWindows(h))
    if (w != h && !PropU(w, L"rc.closed")) ++live;
  if (live == 0) {
    PostMessageW(h, kMsgDisconnectAll, 0, 0);
    return;
  }
  const auto tabs = DockTabs(h, DockOf(h));
  if (IsWindowVisible(h) && tabs.size() > 1) {  // 正在看的：位置先交给旁边那个标签，它露面后自己再关
    auto it = std::find(tabs.begin(), tabs.end(), h);
    if (it != tabs.end()) {
      HWND x = it + 1 != tabs.end() ? *(it + 1) : *(it - 1);
      g_close_after_handoff = true;
      if (HandOff(h, x, false)) {
        g_handoff_until = GetTickCount64() + 2500;
        return;
      }
      g_close_after_handoff = false;
    }
  }
  CloseSelf(h);
}

void CloseTab(HWND h, int idx) {
  if (!g_cb) return;
  if (idx == g_cb->screen_index) {
    CloseCurrentScreen(h);
    return;
  }
  if (HWND t = FindGroupWindow(h, idx, true)) PostMessageW(t, kMsgCloseScreen, 0, 0);
}

// 「+」：有关掉的实体屏时先弹菜单（开回哪块屏 / 新加虚拟屏）；否则转给第 1 块屏的窗口，
// 由它请被控端加一块和本机这块显示器一样大的虚拟屏
void RequestAddScreen(HWND h) {
  if (!g_cb) return;
  HWND main = g_cb->screen_index == 0 ? h : nullptr;
  if (!main)
    for (HWND w : GroupWindows(h))
      if (IdxOf(w) == 0) main = w;
  if (!main) {
    log::Warn("「+」：第 1 块屏的窗口不在，没法加");
    return;
  }
  // 用户：关掉原生屏以后加不回来，「+」只能加虚拟屏。
  // 实体屏按被控端发来的屏幕表（第 1 块屏窗口的属性 rc.phys，位掩码），
  // 连上后才接上的屏、启动时漏数的屏也在里面；旧被控端没有屏幕表，按连接时的屏幕数
  uint32_t phys = PropU(main, L"rc.phys");
  if (!phys) phys = (1u << std::clamp(g_cb->screen_count, 1, 8)) - 1;
  std::vector<int> closed;
  for (int k = 0; k < wire::kMaxScreens; ++k) {
    if (!(phys & (1u << k))) continue;
    bool open = false;
    for (HWND w : GroupWindows(h))
      if (IdxOf(w) == k && !PropU(w, L"rc.closed")) open = true;
    if (!open) closed.push_back(k);
  }
  if (!closed.empty()) {
    HMENU m = CreatePopupMenu();
    for (int k : closed) AppendMenuW(m, MF_STRING, 1 + k, std::format(L"打开屏幕 {}", k + 1).c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 100, L"新加一块虚拟屏");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(h);
    const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
    DestroyMenu(m);
    if (cmd == 0) return;
    if (cmd != 100) {
      const int k = cmd - 1;
      log::Info("「+」：打开关掉的屏幕 {}", k + 1);
      if (k == 0) {  // 第 1 块屏的进程一直在（只是藏着）：挂回标签再切过去
        SendMessageTimeoutW(main, kMsgReopen, DockOf(h), 0, SMTO_NORMAL, 1000, nullptr);
        if (IsWindowVisible(h)) ActivateTab(h, 0);
      } else {  // 其它屏的进程已经退出：请第 1 块屏的进程重新起一个，起好后自己切过来
        PostMessageW(main, kMsgReopenScreen, DockOf(h), k);
      }
      return;
    }
  }
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  int w = 1920, hh = 1080, hz = 60;
  if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
    w = mi.rcMonitor.right - mi.rcMonitor.left;
    hh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
      w = static_cast<int>(dm.dmPelsWidth);
      hh = static_cast<int>(dm.dmPelsHeight);
      if (dm.dmDisplayFrequency > 1) hz = static_cast<int>(dm.dmDisplayFrequency);
    }
  }
  const LPARAM lp = static_cast<LPARAM>(w) | (static_cast<LPARAM>(hh) << 16) | (static_cast<LPARAM>(hz) << 32);
  PostMessageW(main, kMsgAddScreenReq, DockOf(h), lp);
  log::Info("「+」：请被控端加一块 {}x{}@{} 的虚拟屏", w, hh, hz);
}

// 低级键盘钩子：窗口在前台时截获所有按键（包括 Win、Alt+Tab），发给被控端
LRESULT CALLBACK KeyboardHook(int code, WPARAM wp, LPARAM lp) {
  if (code != HC_ACTION || GetForegroundWindow() != g_hwnd) return CallNextHookEx(g_kb_hook, code, wp, lp);
  auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
  if ((k->flags & LLKHF_INJECTED) && k->dwExtraInfo == wire::kInjectedMagic)
    return CallNextHookEx(g_kb_hook, code, wp, lp);  // 同机回环：被控端注入回来的，放行
  bool up = (k->flags & LLKHF_UP) != 0;
  switch (k->vkCode) {
    case VK_LCONTROL: case VK_RCONTROL: g_ctrl = !up; break;
    case VK_LMENU: case VK_RMENU: g_alt = !up; break;
    case VK_LSHIFT: case VK_RSHIFT: g_shift = !up; break;
    case VK_LWIN: case VK_RWIN: g_win = !up; break;
  }
  // 本地快捷键（只在本机响应，不发给被控端）。按界面「快捷键」页的设置，默认 Ctrl+Alt+键
  const unsigned mods = (g_ctrl ? hotkeys::kCtrl : 0) | (g_alt ? hotkeys::kAlt : 0) | (g_shift ? hotkeys::kShift : 0) |
                        (g_win ? hotkeys::kWin : 0);
  if (!up && hotkeys::ModCount(mods) >= 2) {
    using hotkeys::Action;
    auto hit = [&](Action a) {
      const auto& c = g_keys[static_cast<int>(a)];
      return c.mods == mods && c.vk == k->vkCode;
    };
    if (g_keys[static_cast<int>(Action::SwitchScreen)].mods == mods && k->vkCode >= '1' && k->vkCode <= '8') {
      PostMessageW(g_hwnd, kMsgActivateTabPos, k->vkCode - '1', 0);  // 切到本窗口第几个标签
      return 1;
    }
    if (hit(Action::Disconnect)) { PostMessageW(g_hwnd, kMsgDisconnectAll, 0, 0); return 1; }
    if (hit(Action::CloseScreen)) { PostMessageW(g_hwnd, kMsgCloseScreen, 0, 0); return 1; }
    if (hit(Action::Fullscreen)) { ToggleFullscreen(g_hwnd); ShowToolbar(g_hwnd, g_tb.visible); return 1; }
    if (mods == (hotkeys::kCtrl | hotkeys::kAlt) && k->vkCode == 'M') {  // 测一次画面延迟（排查用，不在快捷键页）
      if (g_cb && g_cb->on_measure) g_cb->on_measure();
      return 1;
    }
    if (hit(Action::Toolbar)) {  // 全屏时展开 / 收起标签栏；展开后鼠标不过去，3 秒自己收起
      const bool show = !g_tb.visible;
      ShowToolbar(g_hwnd, show);
      if (show && IsFullscreen(g_hwnd)) SetTimer(g_hwnd, 4, 3000, nullptr);
      return 1;
    }
    if (hit(Action::Stats)) {
      if (g_cb && g_cb->on_toggle_overlay) g_cb->on_toggle_overlay();
      g_overlay_shown = !g_overlay_shown;
      if (g_tb.visible) ShowToolbar(g_hwnd, true);
      return 1;
    }
    if (hit(Action::GameMode)) {
      g_flip = !g_flip;
      ApplyMouseMode();
      log::Info("手动切换鼠标模式 → {}", Relative() ? "游戏模式（相对）" : "桌面模式（绝对）");
      if (Relative()) ShowToolbar(g_hwnd, false);
      else ShowToolbar(g_hwnd, g_tb.visible);
      return 1;
    }
  }
  if (!g_cb || !g_cb->input_enabled) return CallNextHookEx(g_kb_hook, code, wp, lp);
  if (k->scanCode == 0) return CallNextHookEx(g_kb_hook, code, wp, lp);  // 没有扫描码的多媒体键，M1 不转发
  wire::InputMsg m{};
  m.kind = up ? wire::InputKind::KeyUp : wire::InputKind::KeyDown;
  m.scancode = static_cast<uint16_t>(k->scanCode);
  m.flags = (k->flags & LLKHF_EXTENDED) ? 1 : 0;
  Send(m);
  return 1;  // 吞掉，本机不响应
}

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_NCCALCSIZE:
      // 窗口模式：系统只留左右下的边框（Win10 上是看不见的缩放区），去掉标题栏，客户区顶到窗口最上沿
      if (wp && !IsFullscreen(h)) {
        auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
        const LONG top = p->rgrc[0].top;
        DefWindowProcW(h, msg, wp, lp);
        p->rgrc[0].top = top;
        if (IsZoomed(h)) p->rgrc[0].top += TopResizeBand(h);  // 最大化时窗口会超出屏幕一圈边框，往回收
        return 0;
      }
      break;
    case WM_NCHITTEST:
      if (!IsFullscreen(h)) {
        const LRESULT def = DefWindowProcW(h, msg, wp, lp);
        if (def != HTCLIENT) return def;  // 左右下边框：系统缩放
        return CaptionHitTest(h, POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
      }
      break;
    case WM_NCMOUSEMOVE:
    case WM_MOUSELEAVE:
      ClearToolbarHover();  // 鼠标到了标题栏空白处 / 边框 / 窗口外：按钮的悬停高亮收掉
      g_tracking_leave = false;
      break;
    case WM_MOUSEMOVE:
      if (g_drag.active) {  // 按住标签拖动中
        TabDragMove(h);
        return 0;
      }
      if (!g_tracking_leave) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, h, 0};
        g_tracking_leave = TrackMouseEvent(&tme) != FALSE;
      }
      if (!InjectedByUs() && !Relative()) {
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (!g_fit) UpdatePan(h, pt);
        if (GetCapture() == h && !g_tb_swallow && g_left_held && !g_dragout_asked) {  // 拖出了远程窗口
          POINT scr = pt;
          ClientToScreen(h, &scr);
          RECT wr{};
          GetWindowRect(h, &wr);
          HWND under = WindowFromPoint(scr);
          HWND root = under ? GetAncestor(under, GA_ROOT) : nullptr;
          wchar_t cls[64] = {};
          if (root) GetClassNameW(root, cls, 64);
          if (!PtInRect(&wr, scr) && wcscmp(cls, kWndClass) != 0) {  // 外面、也不是别的分屏窗口
            g_dragout_asked = true;
            log::Info("按住左键拖出了远程窗口（第 {} 下）：问被控端拖的是不是文件", g_press);
            if (g_cb && g_cb->on_drag_out) g_cb->on_drag_out(g_press);
          }
        }
        if (GetCapture() == h && !g_tb_swallow) SendDragMove(h, pt.x, pt.y);  // 按住拖动中
        else if (!ToolbarMouseMove(h, pt) && !g_tb_swallow) SendMove(pt.x, pt.y);
      }
      return 0;
    case kMsgHostScreen: {
      auto* r = reinterpret_cast<RECT*>(lp);
      g_host_screen = *r;
      delete r;
      SetRectProps(h, 0, g_host_screen);
      PublishVideoRect(h);
      SetTimer(h, 1, 300, nullptr);  // 之后定时刷新自己画面的位置
      return 0;
    }
    case WM_TIMER:
      if (wp == 1) PublishVideoRect(h);
      if (wp == 2 && Relative()) ApplyMouseMode();  // 锁定被系统清掉了就补上
      if (wp == 5) Reveal(h);  // 接手 1.5 秒还没等到画面：也先露面
      if (wp == 3 || wp == 4) {  // 3：鼠标离开工具条；4：刚打开时亮 4 秒
        KillTimer(h, wp);
        if (wp == 3) g_hide_armed = false;
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        if (!OverToolbar(pt)) ShowToolbar(h, false);
      }
      if (wp == 6) {  // 鼠标在把手上停够 0.3 秒：展开标签栏
        KillTimer(h, 6);
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        if (OverHandle(h, pt) && !Relative()) ShowToolbar(h, true);
      }
      return 0;
    case WM_INPUT: {
      // 游戏模式：读鼠标原始计数（不受本机指针速度/加速影响）。hDevice 为空的是程序注入的，跳过
      if (Relative() && GetForegroundWindow() == h) {
        RAWINPUT ri;
        UINT sz = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) !=
                static_cast<UINT>(-1) &&
            ri.header.dwType == RIM_TYPEMOUSE && ri.header.hDevice &&
            !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && (ri.data.mouse.lLastX || ri.data.mouse.lLastY))
          SendRelMove(ri.data.mouse.lLastX, ri.data.mouse.lLastY);
      }
      break;  // 交给 DefWindowProc 做清理
    }
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT && g_tb.visible) {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        if (OverToolbar(pt)) {
          SetCursor(LoadCursorW(nullptr, IDC_ARROW));
          return TRUE;
        }
      }
      if (LOWORD(lp) == HTCLIENT && g_cb && g_cb->overlay_button && !Relative()) {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        if (const int over = g_cb->overlay_button(pt, false)) {  // 侧边栏上是本机箭头，按钮上是手形
          SetCursor(LoadCursorW(nullptr, over == 2 ? IDC_HAND : IDC_ARROW));
          return TRUE;
        }
      }
      if (LOWORD(lp) == HTCLIENT) {
        if (Relative() && GetForegroundWindow() == h) {
          SetCursor(nullptr);
          return TRUE;
        }
        SetCursor(HostShapeCursor());  // 显示被控端的光标形状（缩放箭头、I 字形…）
        return TRUE;
      }
      break;
    case kMsgCursorShape: {
      g_host_shape = static_cast<wire::CursorKind>(wp);
      // WM_SETCURSOR 只在本机鼠标动的时候来；被控端光标变了（比如停在窗口边上）要马上换
      POINT pt;
      GetCursorPos(&pt);
      if (!Relative() && WindowFromPoint(pt) == h) {
        ScreenToClient(h, &pt);
        RECT rc;
        GetClientRect(h, &rc);
        if (PtInRect(&rc, pt)) SetCursor(HostShapeCursor());
      }
      return 0;
    }
    case kMsgHostCursor:
      g_host_captured = wp != 0;
      g_flip = false;  // 被控端状态变了就回到自动
      ApplyMouseMode();
      if (Relative()) ShowToolbar(h, false);
      else ShowToolbar(h, g_tb.visible);  // 收着也要刷新：把手跟着游戏模式隐藏 / 出现
      return 0;
    case WM_CAPTURECHANGED:
      if (g_drag.active && reinterpret_cast<HWND>(lp) != h) g_drag = {};  // 拖标签时被打断（切走了）：拖出来的窗口留在原地
      if (g_left_held && reinterpret_cast<HWND>(lp) != h) {  // 鼠标被本机拖放接走了：对方那边松开左键
        g_left_held = false;
        if (g_dragout_asked) log::Info("本机接着拖对方的文件：给被控端松开左键");
        SendButton(wire::MouseBtn::Left, false);
      }
      break;
    case WM_ENTERSIZEMOVE:
      g_move_kind = 0;
      break;
    case WM_MOVING:
      if (!g_move_kind) g_move_kind = 1;
      break;
    case WM_SIZING:
      g_move_kind = 2;
      break;
    case WM_SIZE:
    case WM_MOVE:
    case WM_EXITSIZEMOVE:
      if (Relative()) ApplyMouseMode();
      if (msg == WM_SIZE && g_tb.visible) ShowToolbar(h, true);
      if (msg == WM_EXITSIZEMOVE) {
        // 拿着标题栏把整个窗口拖到另一个窗口的标签栏上松手 = 并进去（像 Edge）
        if (g_move_kind == 1 && !IsFullscreen(h)) {
          POINT sp;
          GetCursorPos(&sp);
          if (HWND v = DropTarget(h, sp, DockOf(h))) MergeInto(h, h, v);
        }
        g_move_kind = 0;
      }
      break;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: {
      if (InjectedByUs()) return 0;
      if (g_drag.active) {  // 按住标签拖动中：松左键结束，别的键不理
        if (msg == WM_LBUTTONUP) {
          g_tb_swallow = false;
          TabDragEnd(h);     // 里面先把 g_drag 清掉，下面放开鼠标时 WM_CAPTURECHANGED 就不会再当成「拖动被打断」
          ReleaseCapture();
        }
        return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ? TRUE : 0;
      }
      bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
      // 工具条上的点击：本机处理，不发给被控端
      if (!Relative()) {
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (down && g_cb && g_cb->overlay_button && g_cb->overlay_button(pt, msg == WM_LBUTTONDOWN)) {
          g_tb_swallow = true;  // 点在文件传输侧边栏上：本机处理，松手也不发
          return msg == WM_XBUTTONDOWN ? TRUE : 0;
        }
        if (down && OverToolbar(pt)) {
          g_tb_swallow = true;
          if (msg == WM_LBUTTONDOWN) ToolbarClick(h, pt);
          return msg == WM_XBUTTONDOWN ? TRUE : 0;
        }
        if (down && msg == WM_LBUTTONDOWN && OverHandle(h, pt)) {  // 点把手：马上展开，这一下不发给被控端
          g_tb_swallow = true;
          KillTimer(h, 6);
          ShowToolbar(h, true);
          return 0;
        }
        if (!down && g_tb_swallow) {
          g_tb_swallow = false;
          return msg == WM_XBUTTONUP ? TRUE : 0;
        }
      }
      // 松手时如果正在拖动，松手位置也要走拖动的换算（跨屏 + 离边 8 像素）：
      // 内部版本 14 诊断，跨屏甩窗口 7 次松手都在被控端 x=1919（屏幕最右 1 像素），Windows 据此贴边分屏
      const bool was_dragging = !down && GetCapture() == h;
      if (!Relative()) {
        // 按下前一定把位置发过去。去重会跳过「和上次一样」的坐标，但切过别的屏后，被控端光标早被
        // 那一路挪走了，按下就落在别处、松开时又回来，一下点击变成拖动
        if (down) g_last_x = g_last_y = -1;
        if (was_dragging) SendDragMove(h, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        else SendMove(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));  // 游戏模式下按钮不带位置
      }
      if (msg == WM_LBUTTONDOWN) {
        g_left_held = true;
        ++g_press;
        g_dragout_asked = false;
      } else if (msg == WM_LBUTTONUP) {
        g_left_held = false;
      }
      if (down) SetCapture(h); else ReleaseCapture();
      wire::MouseBtn b = wire::MouseBtn::Left;
      if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) b = wire::MouseBtn::Right;
      else if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) b = wire::MouseBtn::Middle;
      else if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP)
        b = GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? wire::MouseBtn::X1 : wire::MouseBtn::X2;
      SendButton(b, down);
      return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ? TRUE : 0;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
      if (InjectedByUs()) return 0;
      if (msg == WM_MOUSEWHEEL && g_tb.visible) {  // 在「声音」按钮上滚：每格 5%
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &p);
        for (const auto& it : g_tb.items)
          if (it.id == ToolId::Sound && PtInRect(&it.r, p)) {
            SetAudio(h, g_volume + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 5 : -5), false);
            return 0;
          }
        if (OverToolbar(p)) return 0;  // 标签栏上其它地方滚轮不发给对方
      }
      wire::InputMsg m{};
      m.kind = wire::InputKind::MouseWheel;
      m.delta = GET_WHEEL_DELTA_WPARAM(wp);
      m.flags = msg == WM_MOUSEHWHEEL ? 1 : 0;
      Send(m);
      return 0;
    }
    case WM_ACTIVATE:
      if (LOWORD(wp) == WA_INACTIVE) {
        ReleaseAll();  // 失焦时把对端按住的键全部松开，防止「粘键」
        ReleaseOwnClip();
      } else {
        ApplyMouseMode();
      }
      break;
    case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_KEYDOWN: case WM_KEYUP:
      return 0;  // 已由钩子处理；防止 Alt 激活系统菜单
    case WM_SYSCOMMAND:
      if ((wp & 0xFFF0) == SC_KEYMENU) return 0;
      break;
    case kMsgFitVideo:
      FitToVideo(h, static_cast<int>(wp), static_cast<int>(lp));
      return 0;
    case kMsgActivateTab:
      ActivateTab(h, static_cast<int>(wp));
      return 0;
    case kMsgActivateTabPos: {  // Ctrl+Alt+数字：本窗口标签栏的第几个
      const auto tabs = DockTabs(h, DockOf(h));
      if (wp < tabs.size() && tabs[wp] != h) ActivateTab(h, IdxOf(tabs[wp]));
      return 0;
    }
    case kMsgReveal:
      Reveal(h);
      return 0;
    case kMsgHandedOff: {  // 接手的窗口已经露面：前台让给它，自己藏起来
      HWND t = reinterpret_cast<HWND>(wp);
      if (IsWindow(t) && GetForegroundWindow() == h) SetForegroundWindow(t);
      g_handoff_until = 0;
      if (g_close_after_handoff) {  // 点的是 ×：交出去以后把自己关掉
        g_close_after_handoff = false;
        CloseSelf(h);
        return 0;
      }
      HideSelf(h);
      log::Info("标签：本屏（屏幕 {}）已交出去，暂停", g_cb ? g_cb->screen_index + 1 : 0);
      return 0;
    }
    case kMsgCloseScreen:
      CloseCurrentScreen(h);
      return 0;
    case kMsgReopen:  // 第 1 块屏关掉后又从「+」开回来
      RemovePropW(h, L"rc.closed");
      SetPropU(h, L"rc.dock", static_cast<DWORD>(wp));
      BroadcastRelayout(h);
      return 0;
    case kMsgAudioState:  // 声音设置变了
      g_volume = static_cast<int>(wp);
      g_muted = (lp & 1) != 0;
      g_host_mute = (lp & 2) != 0;
      if (g_cb && g_cb->on_audio) g_cb->on_audio(g_volume, g_muted, g_host_mute);
      if (IsWindowVisible(h)) {
        LayoutToolbar(h);
        PushToolbar();
      }
      return 0;
    case kMsgPrivacyState:  // 隐私屏开关变了
      g_privacy = wp != 0;
      if (g_cb && g_cb->on_privacy) g_cb->on_privacy(g_privacy);
      if (IsWindowVisible(h)) {
        LayoutToolbar(h);
        PushToolbar();
      }
      return 0;
    case kMsgReopenScreen:  // 只有第 1 块屏的窗口收：重新起那块屏的进程
      if (g_cb && g_cb->on_reopen_screen) g_cb->on_reopen_screen(static_cast<DWORD>(wp), static_cast<int>(lp));
      return 0;
    case kMsgJoinDock:
      SetPropU(h, L"rc.dock", static_cast<DWORD>(wp));
      return 0;
    case kMsgRelayout:
      if (IsWindowVisible(h)) ShowToolbar(h, g_tb.visible || !IsFullscreen(h));
      return 0;
    case kMsgAddScreenReq:  // 只有第 1 块屏的窗口收：交给 client_main 去请被控端加屏
      if (g_cb && g_cb->on_add_screen)
        g_cb->on_add_screen(static_cast<DWORD>(wp), static_cast<int>(lp & 0xFFFF), static_cast<int>((lp >> 16) & 0xFFFF),
                            static_cast<int>((static_cast<unsigned long long>(lp) >> 32) & 0xFFFF));
      return 0;
    case WM_DROPFILES: {  // 把文件拖进远程窗口 = 传到对方（落点决定放哪）
      auto drop = reinterpret_cast<HDROP>(wp);
      std::vector<std::wstring> paths;
      const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
      for (UINT i = 0; i < n; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        std::wstring p(len, L'\0');
        DragQueryFileW(drop, i, p.data(), len + 1);
        p.resize(len);
        paths.push_back(std::move(p));
      }
      POINT pt{};
      DragQueryPoint(drop, &pt);
      DragFinish(drop);
      int32_t nx = 32767, ny = 32767;
      MapToVideo(pt.x, pt.y, &nx, &ny);  // 落在黑边上就按最近的画面边缘算
      log::Info("拖进来 {} 个文件 / 文件夹，落点 ({},{}) → 画面 ({},{})", paths.size(), pt.x, pt.y, nx, ny);
      if (g_cb && g_cb->on_drop_files && !paths.empty()) g_cb->on_drop_files(std::move(paths), nx, ny);
      return 0;
    }
    case kMsgShowDialog: {
      std::unique_ptr<DialogText> t(reinterpret_cast<DialogText*>(lp));
      rc::ui::Dialog(h, static_cast<rc::ui::Tone>(wp), t->title, t->body);
      return 0;
    }
    case kMsgAddScreenFailed: {
      const wchar_t* why = L"对方没有回应，请两台电脑都换成最新版本。";
      switch (static_cast<wire::AddScreenStatus>(wp)) {
        case wire::AddScreenStatus::Busy: why = L"上一块还在添加，稍等几秒再点。"; break;
        case wire::AddScreenStatus::NoDriver:
          why = L"对方电脑的虚拟屏驱动没装上。请对方用系统服务方式被控，并确认能上网。";
          break;
        case wire::AddScreenStatus::Failed: why = L"对方电脑没认出新屏幕，可以再点一次「+」试试。"; break;
        case wire::AddScreenStatus::TooMany: why = L"已经有 8 块屏了，不能再加。"; break;
        default: break;
      }
      rc::ui::Dialog(h, rc::ui::Tone::Warn, L"没加上虚拟屏", why);
      return 0;
    }
    case WM_COPYDATA: {
      const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
      if (cds && cds->dwData == kCopyTabHandoff && cds->cbData >= sizeof(TabHandoff)) {
        TabHandoff th;
        std::memcpy(&th, cds->lpData, sizeof(th));
        return TakeOverTab(h, th) ? 1 : 0;
      }
      if (cds && cds->dwData == kCopyTearOff && cds->cbData >= sizeof(TearOffMsg)) {
        TearOffMsg m;
        std::memcpy(&m, cds->lpData, sizeof(m));
        return TearOffSelf(h, m) ? 1 : 0;
      }
      break;
    }
    case WM_CLOSE: {
      // 还有别的窗口（拖出来的）时，关这个窗口 = 里面的屏并回另一个窗口，不断开；
      // 只剩这一个窗口时，关 = 断开整个连接
      HWND other = nullptr;
      for (HWND w : GroupWindows(h))
        if (w != h && DockOf(w) != DockOf(h) && IsWindowVisible(w)) other = w;
      if (!other) {
        PostMessageW(h, kMsgDisconnectAll, 0, 0);
        return 0;
      }
      // 拖出来的窗口点 × = 关掉这个窗口里的屏（以前是并回另一个窗口，用户以为关不掉）
      for (HWND m : DockTabs(h, DockOf(h)))
        if (m != h) PostMessageW(m, kMsgCloseScreen, 0, 0);
      log::Info("关闭窗口：关掉这个窗口里的屏（另一个窗口还开着，连接没断）");
      CloseSelf(h);
      return 0;
    }
    case kMsgDisconnectAll:  // 断开整个连接（Ctrl+Alt+Q、全屏时的「断开」、只剩一个窗口时关窗口）
      for (HWND w : GroupWindows(h))
        if (w != h) PostMessageW(w, kMsgGroupClose, 0, 0);
      DestroyWindow(h);
      return 0;
    case kMsgGroupClose:
      DestroyWindow(h);
      return 0;
    case kMsgSetTitle: {
      auto* s = reinterpret_cast<std::wstring*>(lp);
      SetWindowTextW(h, s->c_str());
      delete s;
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;  // 由 D3D 负责
    case WM_DESTROY:
      // 别的窗口把这块屏的标签去掉。先标成已关——别的窗口收到重排时本窗口可能还没销毁完，
      // 不标的话它还会被算进标签里（实测关掉屏幕 2 后屏幕 1 的标签栏上还留着「屏幕 2」）
      SetPropU(h, L"rc.closed", 1);
      BroadcastRelayout(h);
      ReleaseOwnClip();
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

bool RelativeMouseActive() { return Relative(); }

void NotifyFramePresented() {
  if (g_reveal_armed.exchange(false) && g_hwnd) PostMessageW(g_hwnd, kMsgReveal, 0, 0);
}

int DockedBarHeight(HWND h) { return IsFullscreen(h) ? 0 : BarH(h); }

void LoadAudioSettings(int* volume, bool* muted, bool* host_mute) {
  const std::wstring path = hotkeys::SettingsPath();
  *volume = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"audio", L"volume", 100, path.c_str())), 0, 100);
  *muted = GetPrivateProfileIntW(L"audio", L"muted", 0, path.c_str()) != 0;
  if (host_mute) *host_mute = GetPrivateProfileIntW(L"audio", L"host_mute", 0, path.c_str()) != 0;
}

void SetPrivacy(HWND any, bool on) {
  for (HWND w : GroupWindows(any)) PostMessageW(w, kMsgPrivacyState, on ? 1 : 0, 0);
}

void SetHostPhysicalScreens(HWND main, uint32_t mask) {
  if (!main || !mask) return;
  if (PropU(main, L"rc.phys") == mask) return;
  SetPropU(main, L"rc.phys", mask);
}

HWND CreateSessionWindow(const std::wstring& title, int w, int h, SessionCallbacks* cb, bool visible) {
  g_cb = cb;
  LoadAudioSettings(&g_volume, &g_muted, &g_host_mute);
  g_keys = hotkeys::Load();
  {
    std::string list;
    for (int i = 0; i < hotkeys::kCount; ++i) {
      const auto a = static_cast<hotkeys::Action>(i);
      list += std::format("{}{}={}", i ? "，" : "", log::Narrow(hotkeys::IniKey(a)), log::Narrow(hotkeys::Format(a, g_keys[i])));
    }
    log::Info("快捷键：{}", list);
  }
  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  // 任务栏 / Alt+Tab 里显示 BlinkDesk 图标（资源号 1，app\blinkdesk.rc）
  wc.hIcon = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
  wc.hIconSm = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);  // M1 用本地光标，被控端画面里不画光标
  wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  wc.lpszClassName = kWndClass;
  RegisterClassExW(&wc);
  RECT r{0, 0, w, h + 34};
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  r.top = 0;  // 标签栏就是标题栏，没有系统标题栏
  g_hwnd = CreateWindowExW(0, wc.lpszClassName, title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                           CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
  // 让 WM_NCCALCSIZE 立刻生效（去掉系统标题栏），再显示，免得先闪一下旧标题栏
  SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  // 关掉系统的显示 / 隐藏 / 最大化动画。切标签时一个窗口露面、一个藏起来，带动画就像窗口关了又开
  const BOOL no_anim = TRUE;
  DwmSetWindowAttribute(g_hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &no_anim, sizeof(no_anim));
  SetPropU(g_hwnd, L"rc.grp", cb ? cb->group : 0);
  SetPropU(g_hwnd, L"rc.idx", cb ? cb->screen_index + 1 : 1);
  SetPropU(g_hwnd, L"rc.dock", cb && cb->dock ? cb->dock : cb ? cb->group : 0);
  SetPropU(g_hwnd, L"rc.virt", cb ? cb->virtual_no : 0);
  if (visible) ShowWindow(g_hwnd, SW_SHOW);
  g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, wc.hInstance, 0);
  if (!g_kb_hook) log::Warn("键盘钩子安装失败 {}，Win 键等系统组合键将不会转发", GetLastError());
  // 游戏模式用的鼠标原始输入（窗口在前台时才收；不加 NOLEGACY，普通鼠标消息照常有）
  RAWINPUTDEVICE rid{0x01, 0x02, 0, g_hwnd};
  if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) log::Warn("鼠标原始输入注册失败 {}，游戏模式不可用", GetLastError());
  // 接受从资源管理器拖进来的文件。以管理员身份运行时要放行这几个消息，不然普通权限的资源管理器拖不进来
  DragAcceptFiles(g_hwnd, TRUE);
  ChangeWindowMessageFilterEx(g_hwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
  ChangeWindowMessageFilterEx(g_hwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
  ChangeWindowMessageFilterEx(g_hwnd, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);
  SetTimer(g_hwnd, 2, 200, nullptr);  // 游戏模式下定时确认本机光标仍锁在窗口里
  ShowToolbar(g_hwnd, true);  // 刚打开先亮 4 秒，让人知道顶部有工具条
  SetTimer(g_hwnd, 4, 4000, nullptr);
  BroadcastRelayout(g_hwnd);  // 别的窗口把新屏的标签加上
  if (cb && cb->take_over) {
    // 「+」加出来的新屏：请这个窗口组当前显示的窗口把位置交给自己（它切过来）
    for (HWND ow : GroupWindows(g_hwnd))
      if (ow != g_hwnd && DockOf(ow) == DockOf(g_hwnd) && IsWindowVisible(ow)) {
        PostMessageW(ow, kMsgActivateTab, static_cast<WPARAM>(cb->screen_index), 0);
        break;
      }
  }
  return g_hwnd;
}

void ToggleFullscreen(HWND hwnd) {
  LONG style = GetWindowLongW(hwnd, GWL_STYLE);
  if (style & WS_OVERLAPPEDWINDOW) {
    MONITORINFO mi{sizeof(mi)};
    if (GetWindowPlacement(hwnd, &g_prev_place) &&
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
      SetWindowLongW(hwnd, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
      SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                   mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
  } else {
    SetWindowLongW(hwnd, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
    SetWindowPlacement(hwnd, &g_prev_place);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  }
}

void RunMessageLoop() {
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  if (g_kb_hook) UnhookWindowsHookEx(g_kb_hook);
  g_kb_hook = nullptr;
}

}  // namespace rc::client
