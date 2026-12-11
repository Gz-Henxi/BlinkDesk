#include "common/ui_dialog.h"

#include <algorithm>
#include <string>

#include <objidl.h>
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>

// 统一弹窗：分层窗口（UpdateLayeredWindow 逐像素透明），所以圆角抗锯齿、外面一圈柔和阴影。
// 按钮自己画、自己判断点击；回车 = 主按钮，Esc = 次按钮 / 关闭；按住卡片空白处能拖动。
namespace rc::ui {
namespace {

constexpr wchar_t kClass[] = L"BlinkDeskDialog";
constexpr UINT_PTR kTimerFade = 1;
constexpr int kPad = 18;     // 阴影留边（逻辑像素）
constexpr int kCardW = 400;  // 卡片宽

struct State {
  Tone tone;
  std::wstring title, body, primary, secondary;
  float k = 1.0f;  // DPI 缩放
  int w = 0, h = 0;
  RECT card{}, btn[2]{};  // btn[0] 主按钮，btn[1] 次按钮（窗口坐标）
  int hover = -1, pressed = -1;
  bool done = false, result = false;
  int alpha = 0;
  HWND wnd = nullptr;
};

uint32_t ToneColor(Tone t) {
  switch (t) {
    case Tone::Ok: return 0x3ddc97;
    case Tone::Warn: return 0xffb547;
    case Tone::Error: return 0xff5c7a;
    default: return 0x00e5ff;
  }
}
const wchar_t* ToneGlyph(Tone t) {  // Segoe MDL2 Assets
  switch (t) {
    case Tone::Ok: return L"\xE73E";     // 对勾
    case Tone::Warn: return L"\xE7BA";   // 感叹号三角
    case Tone::Error: return L"\xE711";  // 叉
    case Tone::Ask: return L"\xE9CE";    // 问号
    default: return L"\xE946";           // i
  }
}
Gdiplus::Color Gc(uint32_t rgb, BYTE a = 255) { return Gdiplus::Color(a, (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }

void RoundPath(Gdiplus::GraphicsPath& p, float x, float y, float w, float h, float r) {
  const float d = r * 2;
  p.AddArc(x, y, d, d, 180, 90);
  p.AddArc(x + w - d, y, d, d, 270, 90);
  p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
  p.AddArc(x, y + h - d, d, d, 90, 90);
  p.CloseFigure();
}
void FillRound(Gdiplus::Graphics& g, const Gdiplus::RectF& r, float rad, const Gdiplus::Brush& b) {
  Gdiplus::GraphicsPath p;
  RoundPath(p, r.X, r.Y, r.Width, r.Height, rad);
  g.FillPath(&b, &p);
}
void StrokeRound(Gdiplus::Graphics& g, const Gdiplus::RectF& r, float rad, Gdiplus::Color c, float w) {
  Gdiplus::GraphicsPath p;
  RoundPath(p, r.X + w / 2, r.Y + w / 2, r.Width - w, r.Height - w, rad);
  Gdiplus::Pen pen(c, w);
  g.DrawPath(&pen, &p);
}
Gdiplus::RectF F(const RECT& r) {
  return Gdiplus::RectF((float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top));
}

const wchar_t kFace[] = L"Microsoft YaHei UI";

// 量文字：返回高度（宽度限定）
float Measure(Gdiplus::Graphics& g, const std::wstring& s, const Gdiplus::Font& f, float width) {
  if (s.empty()) return 0;
  Gdiplus::RectF out;
  g.MeasureString(s.c_str(), -1, &f, Gdiplus::RectF(0, 0, width, 10000), &out);
  return out.Height;
}
float MeasureW(Gdiplus::Graphics& g, const std::wstring& s, const Gdiplus::Font& f) {
  Gdiplus::RectF out;
  g.MeasureString(s.c_str(), -1, &f, Gdiplus::PointF(0, 0), &out);
  return out.Width;
}

// 按内容算窗口大小和按钮位置
void Layout(State& st) {
  const float k = st.k;
  Gdiplus::Bitmap probe(1, 1, PixelFormat32bppPARGB);
  Gdiplus::Graphics g(&probe);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
  Gdiplus::Font ft(kFace, 16 * k, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  Gdiplus::Font fb(kFace, 13.5f * k, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
  Gdiplus::Font fbtn(kFace, 13.5f * k, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  const float pad = kPad * k, cw = kCardW * k, in = 24 * k, icon = 40 * k;
  const float tx = in + icon + 14 * k, tw = cw - tx - in;
  const float th = Measure(g, st.title, ft, tw);
  const float bh = Measure(g, st.body, fb, tw);
  const float content = std::max(icon, th + (st.body.empty() ? 0 : 6 * k + bh));
  const float btn_top = in + content + 22 * k, btn_h = 36 * k;
  const float ch = btn_top + btn_h + 20 * k;
  st.w = (int)(cw + pad * 2 + 0.5f);
  st.h = (int)(ch + pad * 2 + 0.5f);
  st.card = {(LONG)pad, (LONG)pad, (LONG)(pad + cw), (LONG)(pad + ch)};
  float right = pad + cw - 20 * k;
  for (int i = 0; i < 2; ++i) {
    const std::wstring& label = i == 0 ? st.primary : st.secondary;
    if (label.empty()) {
      st.btn[i] = {};
      continue;
    }
    const float bw = std::max(96 * k, MeasureW(g, label, fbtn) + 40 * k);
    st.btn[i] = {(LONG)(right - bw), (LONG)(pad + btn_top), (LONG)right, (LONG)(pad + btn_top + btn_h)};
    right -= bw + 10 * k;
  }
}

void Render(State& st) {
  const float k = st.k;
  BITMAPINFO bi{};
  bi.bmiHeader = {sizeof(BITMAPINFOHEADER), st.w, -st.h, 1, 32, BI_RGB};
  void* bits = nullptr;
  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  HGDIOBJ old = SelectObject(mem, dib);
  {
    Gdiplus::Bitmap bmp(st.w, st.h, st.w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(bits));
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    const Gdiplus::RectF card = F(st.card);
    const float rad = 14 * k;
    // 阴影：往外一圈圈淡下去，稍微偏下
    for (int i = 14; i >= 1; --i) {
      const float e = i * k;
      Gdiplus::SolidBrush sh(Gdiplus::Color((BYTE)(5 + (14 - i) * 1.2f), 0, 0, 0));
      FillRound(g, Gdiplus::RectF(card.X - e, card.Y - e + 4 * k, card.Width + e * 2, card.Height + e * 2), rad + e, sh);
    }
    // 卡片：深色竖向渐变 + 细边
    Gdiplus::LinearGradientBrush bg(card, Gc(0x1b202b), Gc(0x151921), 90.0f);
    FillRound(g, card, rad, bg);
    StrokeRound(g, card, rad, Gc(0x2a3142), 1.0f * k);
    // 顶部一道状态色的光（左边亮、往右淡）
    const uint32_t tc = ToneColor(st.tone);
    {
      Gdiplus::GraphicsPath clip;
      RoundPath(clip, card.X, card.Y, card.Width, card.Height, rad);
      g.SetClip(&clip);
      Gdiplus::RectF glow(card.X, card.Y, card.Width, 70 * k);
      Gdiplus::LinearGradientBrush gl(glow, Gc(tc, 34), Gc(tc, 0), 90.0f);
      g.FillRectangle(&gl, glow);
      Gdiplus::RectF bar(card.X, card.Y, card.Width, 2.0f * k);
      Gdiplus::LinearGradientBrush bb(bar, Gc(tc, 230), Gc(tc, 0), 0.0f);
      g.FillRectangle(&bb, bar);
      g.ResetClip();
    }
    // 图标：圆底 + 细环 + 字形
    const float in = 24 * k, icon = 40 * k;
    const Gdiplus::RectF ic(card.X + in, card.Y + in, icon, icon);
    Gdiplus::SolidBrush icb(Gc(tc, 36));
    g.FillEllipse(&icb, ic);
    Gdiplus::Pen icp(Gc(tc, 150), 1.2f * k);
    g.DrawEllipse(&icp, ic.X + 0.6f * k, ic.Y + 0.6f * k, ic.Width - 1.2f * k, ic.Height - 1.2f * k);
    {
      Gdiplus::Font fi(L"Segoe MDL2 Assets", 17 * k, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
      Gdiplus::StringFormat sf;
      sf.SetAlignment(Gdiplus::StringAlignmentCenter);
      sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
      Gdiplus::SolidBrush gb(Gc(tc));
      g.DrawString(ToneGlyph(st.tone), -1, &fi, ic, &sf, &gb);
    }
    // 标题 + 正文
    Gdiplus::Font ft(kFace, 16 * k, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fb(kFace, 13.5f * k, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    const float tx = card.X + in + icon + 14 * k, tw = card.GetRight() - in - tx;
    const float th = Measure(g, st.title, ft, tw);
    const float block = th + (st.body.empty() ? 0 : 6 * k + Measure(g, st.body, fb, tw));
    const float ty = card.Y + in + std::max(0.0f, (icon - block) / 2);  // 文字比图标矮时和图标居中对齐
    Gdiplus::SolidBrush white(Gc(0xf1f3f8)), sub(Gc(0xa3abbe));
    g.DrawString(st.title.c_str(), -1, &ft, Gdiplus::RectF(tx, ty, tw, th + 2), nullptr, &white);
    if (!st.body.empty())
      g.DrawString(st.body.c_str(), -1, &fb, Gdiplus::RectF(tx, ty + th + 6 * k, tw, 10000), nullptr, &sub);
    // 按钮
    Gdiplus::Font fbtn(kFace, 13.5f * k, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::StringFormat center;
    center.SetAlignment(Gdiplus::StringAlignmentCenter);
    center.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    for (int i = 0; i < 2; ++i) {
      if (st.btn[i].right == 0) continue;
      const Gdiplus::RectF r = F(st.btn[i]);
      const bool hv = st.hover == i, pr = st.pressed == i && hv;
      if (i == 0) {
        Gdiplus::LinearGradientBrush br(r, Gc(0x00e5ff), Gc(0x7c4dff), 20.0f);
        FillRound(g, r, 9 * k, br);
        if (hv || pr) {
          Gdiplus::SolidBrush ov(pr ? Gdiplus::Color(50, 0, 0, 0) : Gdiplus::Color(34, 255, 255, 255));
          FillRound(g, r, 9 * k, ov);
        }
        Gdiplus::SolidBrush tb(Gc(0x0b0d12));
        g.DrawString((i == 0 ? st.primary : st.secondary).c_str(), -1, &fbtn, r, &center, &tb);
      } else {
        Gdiplus::SolidBrush br(Gc(hv ? 0x232a38 : 0x1d2230));
        FillRound(g, r, 9 * k, br);
        StrokeRound(g, r, 9 * k, hv ? Gc(0x00e5ff, 150) : Gc(0x2f3748), 1.0f * k);
        Gdiplus::SolidBrush tb(Gc(hv ? 0x5ff0ff : 0xc9d1e3));
        g.DrawString(st.secondary.c_str(), -1, &fbtn, r, &center, &tb);
      }
    }
  }
  RECT wr;
  GetWindowRect(st.wnd, &wr);
  POINT pos{wr.left, wr.top}, src{0, 0};
  SIZE size{st.w, st.h};
  BLENDFUNCTION bf{AC_SRC_OVER, 0, (BYTE)st.alpha, AC_SRC_ALPHA};
  UpdateLayeredWindow(st.wnd, screen, &pos, &size, mem, &src, 0, &bf, ULW_ALPHA);
  SelectObject(mem, old);
  DeleteObject(dib);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
}

int HitButton(const State& st, POINT p) {
  for (int i = 0; i < 2; ++i)
    if (st.btn[i].right && PtInRect(&st.btn[i], p)) return i;
  return -1;
}

void Finish(State& st, bool result) {
  st.result = result;
  st.done = true;
}

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  auto* st = reinterpret_cast<State*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  if (m == WM_NCCREATE) {
    st = static_cast<State*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    st->wnd = h;
    SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
  }
  if (!st) return DefWindowProcW(h, m, wp, lp);
  switch (m) {
    case WM_NCHITTEST: {
      POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
      ScreenToClient(h, &p);
      if (HitButton(*st, p) >= 0) return HTCLIENT;
      return PtInRect(&st->card, p) ? HTCAPTION : HTTRANSPARENT;  // 卡片空白处拖动；阴影不挡鼠标
    }
    case WM_MOUSEMOVE: {
      POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
      const int hv = HitButton(*st, p);
      if (hv != st->hover) {
        st->hover = hv;
        Render(*st);
      }
      TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
      TrackMouseEvent(&t);
      return 0;
    }
    case WM_MOUSELEAVE:
    case WM_NCMOUSEMOVE:
      if (st->hover != -1) {
        st->hover = -1;
        Render(*st);
      }
      break;
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
      }
      break;
    case WM_LBUTTONDOWN: {
      POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
      st->pressed = HitButton(*st, p);
      SetCapture(h);
      Render(*st);
      return 0;
    }
    case WM_LBUTTONUP: {
      POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
      ReleaseCapture();
      const int hit = HitButton(*st, p);
      const int was = st->pressed;
      st->pressed = -1;
      if (hit >= 0 && hit == was) Finish(*st, hit == 0);
      else Render(*st);
      return 0;
    }
    case WM_KEYDOWN:
      if (wp == VK_RETURN || wp == VK_SPACE) Finish(*st, true);
      else if (wp == VK_ESCAPE) Finish(*st, false);
      return 0;
    case WM_TIMER:
      if (wp == kTimerFade) {
        st->alpha = std::min(255, st->alpha + 51);
        if (st->alpha >= 255) KillTimer(h, kTimerFade);
        Render(*st);
      }
      return 0;
    case WM_CLOSE:
      Finish(*st, false);
      return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}

}  // namespace

bool Dialog(HWND owner, Tone tone, std::wstring_view title, std::wstring_view body, std::wstring_view primary,
            std::wstring_view secondary) {
  Gdiplus::GdiplusStartupInput gsi;
  ULONG_PTR token = 0;
  Gdiplus::GdiplusStartup(&token, &gsi, nullptr);

  static bool registered = false;
  HINSTANCE inst = GetModuleHandleW(nullptr);
  if (!registered) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = Proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);
    registered = true;
  }
  if (owner && !IsWindow(owner)) owner = nullptr;
  if (owner) owner = GetAncestor(owner, GA_ROOT);

  State st;
  st.tone = tone;
  st.title = title;
  st.body = body;
  st.primary = primary.empty() ? L"知道了" : std::wstring(primary);
  st.secondary = secondary;
  const UINT dpi = owner ? GetDpiForWindow(owner) : GetDpiForSystem();
  st.k = dpi / 96.0f;
  Layout(st);

  // 位置：主窗口可见就居中在它上面，否则在鼠标所在屏幕的中间
  RECT area{};
  if (owner && IsWindowVisible(owner) && !IsIconic(owner)) {
    GetWindowRect(owner, &area);
  } else {
    POINT c;
    GetCursorPos(&c);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(c, MONITOR_DEFAULTTOPRIMARY), &mi);
    area = mi.rcWork;
  }
  const int x = (area.left + area.right - st.w) / 2, y = (area.top + area.bottom - st.h) / 2;
  const DWORD ex = WS_EX_LAYERED | (owner ? WS_EX_TOOLWINDOW : WS_EX_TOPMOST);
  HWND h = CreateWindowExW(ex, kClass, std::wstring(title).c_str(), WS_POPUP, x, y, st.w, st.h, owner, nullptr, inst, &st);
  if (!h) {
    Gdiplus::GdiplusShutdown(token);
    return false;
  }
  const bool owner_was_enabled = owner && IsWindowEnabled(owner);
  if (owner) EnableWindow(owner, FALSE);
  st.alpha = 0;
  Render(st);
  ShowWindow(h, SW_SHOW);
  SetForegroundWindow(h);
  SetFocus(h);
  SetTimer(h, kTimerFade, 16, nullptr);
  MessageBeep(tone == Tone::Error || tone == Tone::Warn ? MB_ICONWARNING : MB_OK);

  MSG msg;
  bool quit = false;
  WPARAM quit_code = 0;
  while (!st.done) {
    const BOOL r = GetMessageW(&msg, nullptr, 0, 0);
    if (r == 0) {
      quit = true;
      quit_code = msg.wParam;
      break;
    }
    if (r < 0) break;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (owner_was_enabled) EnableWindow(owner, TRUE);
  DestroyWindow(h);
  if (owner) SetForegroundWindow(owner);
  if (quit) PostQuitMessage(static_cast<int>(quit_code));
  Gdiplus::GdiplusShutdown(token);
  return st.result;
}

}  // namespace rc::ui
