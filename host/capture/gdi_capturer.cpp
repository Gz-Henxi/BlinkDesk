// GDI BitBlt 兜底采集（FR-201）：DDA 不可用时使用。性能差，但不挑显卡。
#include <dxgi1_2.h>

#include "common/clock.h"
#include "common/log.h"
#include "host/capture/capturer.h"

namespace rc::host {

namespace {

class GdiCapturer : public Capturer {
 public:
  ~GdiCapturer() override {
    if (bmp_) DeleteObject(bmp_);
    if (mem_dc_) DeleteDC(mem_dc_);
  }
  const char* Name() const override { return "GDI"; }

  bool Init(int display_index) {
    auto displays = EnumerateDisplays();
    if (display_index >= 0 && display_index < static_cast<int>(displays.size())) {
      display_ = displays[display_index];
    } else {
      display_.desktop_rect = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
      display_.device_name = L"(primary)";
    }
    w_ = display_.desktop_rect.right - display_.desktop_rect.left;
    h_ = display_.desktop_rect.bottom - display_.desktop_rect.top;
    w_ &= ~1;  // 编码器要求偶数宽高
    h_ &= ~1;

    if (!CreateD3DDevice(nullptr, &device_, &context_)) return false;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> ad;
    if (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&ad))) ad.As(&adapter_);

    HDC screen = GetDC(nullptr);
    mem_dc_ = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w_;
    bi.bmiHeader.biHeight = -h_;  // 自上而下
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bmp_ = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits_, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!bmp_) return false;
    SelectObject(mem_dc_, bmp_);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w_;
    td.Height = h_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex_))) return false;
    log::Info("采集: GDI BitBlt {}x{} 显示器 {}", w_, h_, log::Narrow(display_.device_name));
    return true;
  }

  CaptureResult Acquire(int timeout_ms, CapturedFrame* out) override {
    // GDI 没有变化通知：按调用节奏每次都抓。timeout 用来让出时间片，避免空转
    if (timeout_ms > 0) Sleep(static_cast<DWORD>(timeout_ms));
    HDC screen = GetDC(nullptr);
    BOOL ok = BitBlt(mem_dc_, 0, 0, w_, h_, screen, display_.desktop_rect.left, display_.desktop_rect.top,
                     SRCCOPY | CAPTUREBLT);
    ReleaseDC(nullptr, screen);
    if (!ok) return CaptureResult::Lost;  // 安全桌面或会话断开
    context_->UpdateSubresource(tex_.Get(), 0, nullptr, bits_, w_ * 4, 0);
    out->texture = tex_.Get();
    out->ts_us = NowUs();
    out->width = w_;
    out->height = h_;
    return CaptureResult::Ok;
  }

 private:
  HDC mem_dc_ = nullptr;
  HBITMAP bmp_ = nullptr;
  void* bits_ = nullptr;
  ComPtr<ID3D11Texture2D> tex_;
  int w_ = 0, h_ = 0;
};

}  // namespace

std::unique_ptr<Capturer> CreateGdiCapturer(int display_index) {
  auto c = std::make_unique<GdiCapturer>();
  if (!c->Init(display_index)) {
    log::Error("GDI 采集初始化失败");
    return nullptr;
  }
  return c;
}

}  // namespace rc::host
