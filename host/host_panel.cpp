// 被控端侧边栏，见 host_panel.h。
// 画法：GDI+ 画圆角底和按钮，GDI 写字（清晰）；风格 A「深色电竞」：深色底、青色强调、「断开」红色。
#include "host/host_panel.h"

#include <windows.h>
#include <windowsx.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

#include "common/clock.h"
#include "common/log.h"

#pragma comment(lib, "gdiplus.lib")

namespace rc::host {
namespace {

constexpr UINT kMsgUpdate = WM_APP + 1;
constexpr UINT_PTR kTimerTick = 2;
constexpr wchar_t kClass[] = L"BlinkDeskHostPanel";

enum class Hit { None, Handle, Collapse, Disconnect, Body };

std::mutex g_mu;
PanelState g_next;  // 别的线程给的最新状态（g_mu 保护）
std::function<void()> g_on_disconnect;
std::atomic<HWND> g_hwnd{nullptr};

// 下面只在窗口线程里用
PanelState g_cur;
bool g_open = false;
Hit g_hover = Hit::None;
bool g_tracking = false;
HFONT g_font_head = nullptr, g_font_body = nullptr, g_font_icon = nullptr;
UINT g_font_dpi = 0;

// ---- 隐私屏----
constexpr UINT kMsgPrivacy = WM_APP + 2;
constexpr wchar_t kBlackClass[] = L"BlinkDeskPrivacy";
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
std::atomic<bool> g_privacy_want{false};
std::atomic<int> g_privacy_state{0};  // 0 关 1 开 2 系统不支持 3 失败
std::vector<HWND> g_black;            // 每块显示器一个黑窗口（窗口线程用）

int S(HWND h, int v) { return MulDiv(v, GetDpiForWindow(h), 96); }

// WDA_EXCLUDEFROMCAPTURE 要 Windows 10 2004（内部版本 19041）起；更早的系统会当成 WDA_MONITOR，
// 画面里也是黑的（控制端看不见），所以旧系统直接说不支持
bool CaptureExcludeSupported() {
  using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
  static const DWORD build = [] {
    OSVERSIONINFOW v{sizeof(v)};
    if (auto f = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))) f(&v);
    return v.dwBuildNumber;
  }();
  return build >= 19041;
}

LRESULT CALLBACK BlackProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_NCHITTEST:
      return HTTRANSPARENT;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT rc;
      GetClientRect(h, &rc);
      FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
      const int px = MulDiv(16, GetDpiForWindow(h), 96);
      HFONT f = CreateFontW(-px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
      HGDIOBJ old = SelectObject(dc, f);
      SetBkMode(dc, TRANSPARENT);
      SetTextColor(dc, RGB(0x5a, 0x60, 0x6e));
      const wchar_t kText[] = L"这台电脑正在被远程使用";
      DrawTextW(dc, kText, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
      SelectObject(dc, old);
      DeleteObject(f);
      EndPaint(h, &ps);
      return 0;
    }
  }
  return DefWindowProcW(h, msg, wp, lp);
}

void DestroyBlack() {
  for (HWND b : g_black) DestroyWindow(b);
  g_black.clear();
}

BOOL CALLBACK AddMonitor(HMONITOR, HDC, LPRECT r, LPARAM lp) {
  reinterpret_cast<std::vector<RECT>*>(lp)->push_back(*r);
  return TRUE;
}

// 重新置顶。隐私屏开着时侧边栏藏起来（开着隐私屏还露着侧边栏的话，对方电脑前的人就能点「断开」），
// 只把黑窗口顶到最上面；没开时才顶侧边栏
void RaiseAll(HWND panel) {
  for (HWND b : g_black) SetWindowPos(b, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
  if (g_black.empty()) SetWindowPos(panel, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
}

void Place(HWND h);

// 按 g_privacy_want 建 / 拆黑窗口（显示器变了也调一次，重新按显示器建）
void ApplyPrivacy(HWND panel, bool connected) {
  const bool had = !g_black.empty();
  DestroyBlack();
  if (!g_privacy_want || !connected) {
    if (had) log::Info("隐私屏：已关");
    g_privacy_state = 0;
    if (had) Place(panel);  // 侧边栏回来
    InvalidateRect(panel, nullptr, FALSE);
    return;
  }
  if (!CaptureExcludeSupported()) {
    log::Warn("隐私屏：这台电脑的 Windows 太旧（要 Windows 10 2004 及以上），没开");
    g_privacy_state = 2;
    return;
  }
  std::vector<RECT> mons;
  EnumDisplayMonitors(nullptr, nullptr, AddMonitor, reinterpret_cast<LPARAM>(&mons));
  for (const RECT& r : mons) {
    HWND b = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                             kBlackClass, L"", WS_POPUP, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr,
                             nullptr, GetModuleHandleW(nullptr), nullptr);
    DWORD aff = 0;
    if (!b || !SetLayeredWindowAttributes(b, 0, 255, LWA_ALPHA) || !SetWindowDisplayAffinity(b, WDA_EXCLUDEFROMCAPTURE) ||
        !GetWindowDisplayAffinity(b, &aff) || aff != WDA_EXCLUDEFROMCAPTURE) {
      // 盖上了却没法从画面里去掉：控制端也会看到黑屏，宁可不开
      log::Warn("隐私屏：黑窗口没法从画面里去掉（错误 {}），没开", GetLastError());
      if (b) DestroyWindow(b);
      DestroyBlack();
      g_privacy_state = 3;
      return;
    }
    g_black.push_back(b);
  }
  for (HWND b : g_black) ShowWindow(b, SW_SHOWNOACTIVATE);
  RaiseAll(panel);
  ShowWindow(panel, SW_HIDE);  // 隐私屏开着时侧边栏藏起来
  g_privacy_state = 1;
  log::Info("隐私屏：已开（{} 块显示器）", g_black.size());
  InvalidateRect(panel, nullptr, FALSE);
}

RECT WorkArea() {
  MONITORINFO mi{sizeof(mi)};
  GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
  return mi.rcWork;
}

void EnsureFonts(HWND h) {
  const UINT dpi = GetDpiForWindow(h);
  if (dpi == g_font_dpi && g_font_head) return;
  for (HFONT* f : {&g_font_head, &g_font_body, &g_font_icon})
    if (*f) DeleteObject(*f), *f = nullptr;
  auto mk = [&](int px, int weight, const wchar_t* face) {
    return CreateFontW(-MulDiv(px, dpi, 96), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
  };
  g_font_head = mk(14, FW_SEMIBOLD, L"Microsoft YaHei UI");
  g_font_body = mk(12, FW_NORMAL, L"Microsoft YaHei UI");
  g_font_icon = mk(11, FW_NORMAL, L"Segoe MDL2 Assets");
  g_font_dpi = dpi;
}

SIZE PanelSize(HWND h) {
  if (!g_open) return {S(h, 24), S(h, 96)};
  return {S(h, 264), S(h, g_cur.files.empty() ? 160 : 190)};
}

// 各部分在窗口里的位置（客户区像素）
struct Layout {
  RECT collapse_icon{}, collapse_btn{}, disconnect_btn{};
};
Layout GetLayout(HWND h) {
  Layout l;
  const SIZE sz = PanelSize(h);
  if (!g_open) return l;
  const int pad = S(h, 16), bh = S(h, 32), gap = S(h, 10);
  l.collapse_icon = {sz.cx - pad - S(h, 26), S(h, 12), sz.cx - pad + S(h, 4), S(h, 40)};
  const int bw = (sz.cx - pad * 2 - gap) / 2;
  l.collapse_btn = {pad, sz.cy - S(h, 14) - bh, pad + bw, sz.cy - S(h, 14)};
  l.disconnect_btn = {pad + bw + gap, l.collapse_btn.top, sz.cx - pad, l.collapse_btn.bottom};
  return l;
}

Hit HitTest(HWND h, POINT pt) {
  RECT rc;
  GetClientRect(h, &rc);
  if (!PtInRect(&rc, pt)) return Hit::None;
  if (!g_open) return Hit::Handle;
  const Layout l = GetLayout(h);
  if (PtInRect(&l.collapse_icon, pt) || PtInRect(&l.collapse_btn, pt)) return Hit::Collapse;
  if (PtInRect(&l.disconnect_btn, pt)) return Hit::Disconnect;
  return Hit::Body;
}

// 放到主屏工作区右边、上下居中；右边两个圆角伸出窗口外，看起来是从屏幕边上长出来的
void Place(HWND h) {
  if (!g_cur.connected || !g_black.empty()) {  // 隐私屏开着时不显示
    ShowWindow(h, SW_HIDE);
    return;
  }
  const RECT wa = WorkArea();
  // 先挪到主屏上，GetDpiForWindow 才是主屏的 DPI
  SetWindowPos(h, HWND_TOPMOST, wa.right - 1, wa.top, 1, 1, SWP_NOACTIVATE);
  const SIZE sz = PanelSize(h);
  // 离顶 15%（以前上下居中，和控制端画面里的传输侧边栏叠在一起）
  const int x = wa.right - sz.cx, y = wa.top + (wa.bottom - wa.top) * 15 / 100;
  const int r = S(h, 16);
  SetWindowRgn(h, CreateRoundRectRgn(0, 0, sz.cx + r, sz.cy + 1, r, r), FALSE);
  SetWindowPos(h, HWND_TOPMOST, x, y, sz.cx, sz.cy, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  InvalidateRect(h, nullptr, FALSE);
}

std::wstring Duration(uint64_t us) {
  const uint64_t s = us / 1'000'000;
  if (s < 60) return std::format(L"已连接 {} 秒", s);
  if (s < 3600) return std::format(L"已连接 {} 分 {} 秒", s / 60, s % 60);
  return std::format(L"已连接 {} 小时 {} 分", s / 3600, (s % 3600) / 60);
}

Gdiplus::Color Gc(uint32_t rgb, BYTE a = 255) {
  return Gdiplus::Color(a, static_cast<BYTE>(rgb >> 16), static_cast<BYTE>(rgb >> 8), static_cast<BYTE>(rgb));
}
void FillRound(Gdiplus::Graphics& g, const RECT& r, float rad, const Gdiplus::Color& c) {
  Gdiplus::GraphicsPath p;
  const float x = static_cast<float>(r.left), y = static_cast<float>(r.top), w = static_cast<float>(r.right - r.left),
              ht = static_cast<float>(r.bottom - r.top), d = rad * 2;
  p.AddArc(x, y, d, d, 180, 90);
  p.AddArc(x + w - d, y, d, d, 270, 90);
  p.AddArc(x + w - d, y + ht - d, d, d, 0, 90);
  p.AddArc(x, y + ht - d, d, d, 90, 90);
  p.CloseFigure();
  Gdiplus::SolidBrush b(c);
  g.FillPath(&b, &p);
}
void Text(HDC dc, const std::wstring& s, RECT r, HFONT f, uint32_t rgb, UINT fmt) {
  SelectObject(dc, f);
  SetTextColor(dc, RGB(rgb >> 16, (rgb >> 8) & 255, rgb & 255));
  DrawTextW(dc, s.c_str(), static_cast<int>(s.size()), &r, fmt | DT_NOPREFIX);
}

void Paint(HWND h, HDC target) {
  RECT rc;
  GetClientRect(h, &rc);
  const int w = rc.right, ht = rc.bottom;
  HDC dc = CreateCompatibleDC(target);
  HBITMAP bmp = CreateCompatibleBitmap(target, w, ht);
  HGDIOBJ old_bmp = SelectObject(dc, bmp);
  EnsureFonts(h);
  SetBkMode(dc, TRANSPARENT);
  {
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::SolidBrush bg(Gc(0x12151c));
    g.FillRectangle(&bg, 0, 0, w, ht);
    Gdiplus::SolidBrush stripe(Gc(0x00e5ff));  // 左边一道青色竖条
    g.FillRectangle(&stripe, 0, S(h, 12), S(h, 3), ht - S(h, 24));
    if (!g_open) {
      if (g_hover == Hit::Handle) {
        Gdiplus::SolidBrush hl(Gc(0xffffff, 18));
        g.FillRectangle(&hl, 0, 0, w, ht);
      }
      // 中间一个青色圆点 = 正在被控制；有文件在收时下面一条小进度
      const float d = static_cast<float>(S(h, 8));
      Gdiplus::SolidBrush dot(Gc(0x00e5ff));
      g.FillEllipse(&dot, (w - d) / 2 + S(h, 1), ht / 2.0f - d / 2, d, d);
      if (g_cur.files_frac >= 0) {
        const int bx = (w - S(h, 4)) / 2 + S(h, 1), y0 = ht / 2 + S(h, 12), y1 = ht - S(h, 12);
        Gdiplus::SolidBrush tr(Gc(0x00e5ff, 64));
        g.FillRectangle(&tr, bx, y0, S(h, 4), y1 - y0);
        const int fh = static_cast<int>((y1 - y0) * std::clamp(g_cur.files_frac, 0.0f, 1.0f));
        g.FillRectangle(&dot, bx, y1 - fh, S(h, 4), fh);
      }
    } else {
      const Layout l = GetLayout(h);
      if (g_hover == Hit::Collapse) FillRound(g, l.collapse_icon, static_cast<float>(S(h, 6)), Gc(0xffffff, 24));
      FillRound(g, l.collapse_btn, static_cast<float>(S(h, 7)), Gc(g_hover == Hit::Collapse ? 0x262e3f : 0x1b2230));
      FillRound(g, l.disconnect_btn, static_cast<float>(S(h, 7)), Gc(0xff5c7a, g_hover == Hit::Disconnect ? 70 : 38));
      const float d = static_cast<float>(S(h, 8));
      Gdiplus::SolidBrush dot(Gc(0x00e5ff));
      g.FillEllipse(&dot, static_cast<float>(S(h, 16)), static_cast<float>(S(h, 20)), d, d);
      if (!g_cur.files.empty() && g_cur.files_frac >= 0) {
        const int x = S(h, 16), y = S(h, 128), bw = w - S(h, 32);
        Gdiplus::SolidBrush tr(Gc(0x00e5ff, 56));
        g.FillRectangle(&tr, x, y, bw, S(h, 4));
        g.FillRectangle(&dot, x, y, static_cast<int>(bw * std::clamp(g_cur.files_frac, 0.0f, 1.0f)), S(h, 4));
      }
    }
  }
  if (!g_open) {
    Text(dc, L"\xE76B", {0, S(h, 8), w + S(h, 2), S(h, 30)}, g_font_icon, 0xe6eaf2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  } else {
    const Layout l = GetLayout(h);
    const int x = S(h, 32), right = w - S(h, 16);
    Text(dc, L"正在被远程控制", {x, S(h, 12), right - S(h, 30), S(h, 36)}, g_font_head, 0xe6eaf2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    Text(dc, L"\xE76C", l.collapse_icon, g_font_icon, 0xc9d1e3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    const int lx = S(h, 16);
    Text(dc, L"对方：" + g_cur.peer, {lx, S(h, 50), right, S(h, 70)}, g_font_body, 0x8b93a7,
         DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    Text(dc, Duration(NowUs() - g_cur.since_us) + (g_privacy_state == 1 ? L"  ·  隐私屏开着" : L""), {lx, S(h, 72), right, S(h, 92)},
         g_font_body, g_privacy_state == 1 ? 0x5ff0ff : 0x8b93a7,
         DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (!g_cur.files.empty())
      Text(dc, g_cur.files, {lx, S(h, 100), right, S(h, 122)}, g_font_body, 0x5ff0ff,
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    Text(dc, L"收起", l.collapse_btn, g_font_body, 0xc9d1e3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    Text(dc, L"断开", l.disconnect_btn, g_font_head, 0xff5c7a, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  }
  BitBlt(target, 0, 0, w, ht, dc, 0, 0, SRCCOPY);
  SelectObject(dc, old_bmp);
  DeleteObject(bmp);
  DeleteDC(dc);
}

void SetOpen(HWND h, bool open) {
  if (g_open == open) return;
  g_open = open;
  g_hover = Hit::None;
  Place(h);
}

LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;  // 点它不抢走前台窗口的焦点
    case WM_NCHITTEST:
      return HTCLIENT;
    case kMsgUpdate: {
      PanelState s;
      {
        std::lock_guard lk(g_mu);
        s = g_next;
      }
      const bool was = g_cur.connected;
      const bool resize = s.files.empty() != g_cur.files.empty();
      const bool new_files = s.files_id && s.files_id != g_cur.files_id;
      g_cur = s;
      // 刚连上、开始收新的文件时都展开，一直开着，用户点「收起」才收（以前 8 秒后自己收起）
      if ((s.connected && !was) || (s.connected && new_files && !g_open)) {
        g_open = true;
        Place(h);
        if (!was && g_privacy_want) ApplyPrivacy(h, true);  // 隐私屏的请求比「连上了」先到：现在补上
      } else if (!s.connected && was) {
        g_privacy_want = false;  // 断开：隐私屏跟着关
        ApplyPrivacy(h, false);
        g_open = false;
        Place(h);
      } else if (resize && g_open) {
        Place(h);
      } else {
        InvalidateRect(h, nullptr, FALSE);
      }
      return 0;
    }
    case WM_TIMER:
      if (wp == kTimerTick && g_cur.connected) {
        // 每秒：刷新「已连接多久」；顺便把自己重新放到最上层（别的置顶窗口可能盖住了）
        static int n = 0;
        if (++n % 3 == 0) RaiseAll(h);
        if (g_open) InvalidateRect(h, nullptr, FALSE);
      }
      return 0;
    case WM_MOUSEMOVE: {
      if (!g_tracking) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        g_tracking = TrackMouseEvent(&t) != FALSE;
      }
      const Hit hit = HitTest(h, {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
      if (hit != g_hover) {
        g_hover = hit;
        InvalidateRect(h, nullptr, FALSE);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      g_tracking = false;
      if (g_hover != Hit::None) {
        g_hover = Hit::None;
        InvalidateRect(h, nullptr, FALSE);
      }
      return 0;
    case WM_SETCURSOR: {
      POINT pt;
      GetCursorPos(&pt);
      ScreenToClient(h, &pt);
      const Hit hit = HitTest(h, pt);
      SetCursor(LoadCursorW(nullptr, hit == Hit::Body || hit == Hit::None ? IDC_ARROW : IDC_HAND));
      return TRUE;
    }
    case WM_LBUTTONDOWN: {
      const Hit hit = HitTest(h, {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
      if (hit == Hit::Handle) {
        log::Info("被控端侧边栏：展开");
        SetOpen(h, true);
      } else if (hit == Hit::Collapse) {
        log::Info("被控端侧边栏：收起");
        SetOpen(h, false);
      } else if (hit == Hit::Disconnect) {
        log::Conn("被控端侧边栏：被控端的人点了「断开」");
        if (g_on_disconnect) g_on_disconnect();
      }
      return 0;
    }
    case WM_DPICHANGED:
      Place(h);
      return 0;
    case kMsgPrivacy:
      ApplyPrivacy(h, g_cur.connected);
      return 0;
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:  // 分辨率 / 任务栏位置变了：重新贴边
      if (msg == WM_DISPLAYCHANGE && g_privacy_want) ApplyPrivacy(h, g_cur.connected);  // 显示器变了：黑窗口按新布局重建
      Place(h);
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      Paint(h, dc);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_CLOSE:
      DestroyWindow(h);
      return 0;
    case WM_DESTROY:
      g_hwnd = nullptr;
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

void PanelThread() {
  // 系统服务方式下本进程可能在登录界面那张桌面上启动：侧边栏固定放在用户桌面（Default）上
  if (HDESK d = OpenDesktopW(L"Default", 0, FALSE, GENERIC_ALL)) {
    if (!SetThreadDesktop(d)) CloseDesktop(d);
  }
  Gdiplus::GdiplusStartupInput gsi;
  ULONG_PTR gtok = 0;
  Gdiplus::GdiplusStartup(&gtok, &gsi, nullptr);
  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = Proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = kClass;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  RegisterClassExW(&wc);
  WNDCLASSEXW bc{sizeof(bc)};  // 隐私屏的黑窗口
  bc.lpfnWndProc = BlackProc;
  bc.hInstance = wc.hInstance;
  bc.lpszClassName = kBlackClass;
  bc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  RegisterClassExW(&bc);
  const RECT wa = WorkArea();
  HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"BlinkDesk", WS_POPUP,
                           wa.right - 24, wa.top, 24, 96, nullptr, nullptr, wc.hInstance, nullptr);
  if (!h) {
    log::Warn("被控端侧边栏：建窗口失败 {}", GetLastError());
    Gdiplus::GdiplusShutdown(gtok);
    return;
  }
  g_hwnd = h;
  SetTimer(h, kTimerTick, 1000, nullptr);
  PostMessageW(h, kMsgUpdate, 0, 0);
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  Gdiplus::GdiplusShutdown(gtok);
}

}  // namespace

void PanelStart(std::function<void()> on_disconnect) {
  g_on_disconnect = std::move(on_disconnect);
  std::thread(PanelThread).detach();  // 进程退出时跟着结束
}

void PanelUpdate(const PanelState& s) {
  {
    std::lock_guard lk(g_mu);
    if (s.connected == g_next.connected && s.peer == g_next.peer && s.since_us == g_next.since_us && s.files == g_next.files && s.files_id == g_next.files_id &&
        static_cast<int>(s.files_frac * 100) == static_cast<int>(g_next.files_frac * 100))
      return;
    g_next = s;
  }
  if (HWND h = g_hwnd.load()) PostMessageW(h, kMsgUpdate, 0, 0);
}

void PanelStop() {
  if (HWND h = g_hwnd.load()) PostMessageW(h, WM_CLOSE, 0, 0);
}

void PanelSetPrivacy(bool on) {
  if (g_privacy_want.exchange(on) == on) return;
  if (HWND h = g_hwnd.load()) PostMessageW(h, kMsgPrivacy, 0, 0);
}

int PanelPrivacyState() { return g_privacy_state.load(); }

}  // namespace rc::host
