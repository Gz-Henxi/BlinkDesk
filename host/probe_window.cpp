#include "host/probe_window.h"

namespace rc::host {

namespace {

bool g_white = false;

LRESULT CALLBACK ProbeProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case kMsgProbeToggle:
      g_white = (wp & 1) != 0;
      InvalidateRect(h, nullptr, FALSE);
      UpdateWindow(h);  // 立刻重绘，不等下一轮消息
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT r;
      GetClientRect(h, &r);
      FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(g_white ? WHITE_BRUSH : BLACK_BRUSH)));
      EndPaint(h, &ps);
      return 0;
    }
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

HWND CreateProbeWindow(const RECT& rc) {
  WNDCLASSW wc{};
  wc.lpfnWndProc = ProbeProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"RcProbeWindow";
  RegisterClassW(&wc);
  HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"rc-probe",
                           WS_POPUP | WS_VISIBLE, rc.left, rc.top, kProbeSize, kProbeSize, nullptr, nullptr,
                           wc.hInstance, nullptr);
  return h;
}

}  // namespace rc::host
