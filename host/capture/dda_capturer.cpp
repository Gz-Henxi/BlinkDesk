// DXGI Desktop Duplication 采集（FR-201）
#include <d3d11_4.h>
#include <dxgi1_6.h>

#include "common/clock.h"
#include "common/log.h"
#include "host/capture/capturer.h"

namespace rc::host {

std::unique_ptr<Capturer> CreateGdiCapturer(int display_index);  // gdi_capturer.cpp

namespace {

struct OutputRef {
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<IDXGIOutput> output;
  DisplayInfo info;
};

std::vector<OutputRef> EnumOutputs() {
  std::vector<OutputRef> list;
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return list;
  ComPtr<IDXGIAdapter1> adapter;
  for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    ComPtr<IDXGIOutput> out;
    for (UINT o = 0; adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
      DXGI_OUTPUT_DESC od{};
      out->GetDesc(&od);
      if (!od.AttachedToDesktop) continue;
      OutputRef r{adapter, out, {}};
      r.info.index = static_cast<int>(list.size());
      r.info.adapter_name = ad.Description;
      r.info.device_name = od.DeviceName;
      r.info.desktop_rect = od.DesktopCoordinates;
      r.info.rotation = od.Rotation;
      list.push_back(std::move(r));
    }
  }
  return list;
}

// 采集线程要跟随当前输入桌面（Default / Winlogon），否则锁屏后拿不到画面。
// 普通用户进程切不到 Winlogon，这里失败是预期的；M3 由 SYSTEM 服务拉起后才完整生效。
void FollowInputDesktop() {
  HDESK d = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (!d) return;
  if (!SetThreadDesktop(d)) {
    CloseDesktop(d);
    return;
  }
  // 线程桌面句柄由系统持有，切换成功后不关闭
}

class DdaCapturer : public Capturer {
 public:
  const char* Name() const override { return api_; }

  bool Init(OutputRef& ref) {
    FollowInputDesktop();
    adapter_ = ref.adapter;
    output_ = ref.output;
    display_ = ref.info;
    if (!CreateD3DDevice(adapter_.Get(), &device_, &context_)) return false;

    HRESULT hr = E_FAIL;
    ComPtr<IDXGIOutput6> o6;
    ComPtr<IDXGIOutput5> o5;
    ComPtr<IDXGIOutput1> o1;
    const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
    if (SUCCEEDED(ref.output.As(&o6))) {
      hr = o6->DuplicateOutput1(device_.Get(), 0, 1, fmts, &dup_);
      api_ = "DDA/Output6";
    }
    if (FAILED(hr) && SUCCEEDED(ref.output.As(&o5))) {
      hr = o5->DuplicateOutput1(device_.Get(), 0, 1, fmts, &dup_);
      api_ = "DDA/Output5";
    }
    if (FAILED(hr) && SUCCEEDED(ref.output.As(&o1))) {
      hr = o1->DuplicateOutput(device_.Get(), &dup_);
      api_ = "DDA/Output1";
    }
    if (FAILED(hr)) {
      log::Warn("DDA 初始化失败 {}（E_ACCESSDENIED=安全桌面，DXGI_ERROR_UNSUPPORTED=混合显卡适配器不对）", log::Hr(hr));
      return false;
    }
    DXGI_OUTDUPL_DESC dd{};
    dup_->GetDesc(&dd);
    width_ = static_cast<int>(dd.ModeDesc.Width);
    height_ = static_cast<int>(dd.ModeDesc.Height);
    if (dd.ModeDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
      log::Warn("DDA 输出格式 {} 不是 BGRA8（HDR 桌面？）M1 只支持 SDR", static_cast<int>(dd.ModeDesc.Format));
    }
    if (display_.rotation != DXGI_MODE_ROTATION_IDENTITY && display_.rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
      log::Warn("显示器处于旋转状态 {}，M1 不做旋转校正", display_.rotation);
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = device_->CreateTexture2D(&td, nullptr, &copy_);
    if (FAILED(hr)) return false;
    log::Info("采集: {} {}x{} 显示器 {} 适配器 {}", api_, width_, height_, log::Narrow(display_.device_name),
              log::Narrow(display_.adapter_name));
    return true;
  }

  CaptureResult Acquire(int timeout_ms, CapturedFrame* out) override {
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = dup_->AcquireNextFrame(static_cast<UINT>(timeout_ms), &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return CaptureResult::Timeout;
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) return CaptureResult::Lost;
    if (FAILED(hr)) {
      log::Warn("AcquireNextFrame 失败 {}", log::Hr(hr));
      return CaptureResult::Lost;
    }
    CaptureResult r = CaptureResult::Timeout;
    if (info.LastPresentTime.QuadPart != 0) {  // 0 表示只有鼠标指针变化
      ComPtr<ID3D11Texture2D> tex;
      if (SUCCEEDED(res.As(&tex))) {
        context_->CopyResource(copy_.Get(), tex.Get());
        out->texture = copy_.Get();
        out->ts_us = NowUs();
        out->width = width_;
        out->height = height_;
        r = CaptureResult::Ok;
      }
    }
    dup_->ReleaseFrame();
    return r;
  }

  bool Refresh() override {
    ComPtr<IDXGIOutputDuplication> nd;
    const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
    ComPtr<IDXGIOutput5> o5;
    ComPtr<IDXGIOutput1> o1;
    dup_.Reset();  // 同一个输出同时只能有一个复制对象：先放掉旧的
    HRESULT hr = E_FAIL;
    if (SUCCEEDED(output_.As(&o5))) hr = o5->DuplicateOutput1(device_.Get(), 0, 1, fmts, &nd);
    if (FAILED(hr) && SUCCEEDED(output_.As(&o1))) hr = o1->DuplicateOutput(device_.Get(), &nd);
    if (FAILED(hr)) return false;
    DXGI_OUTDUPL_DESC dd{};
    nd->GetDesc(&dd);
    if (static_cast<int>(dd.ModeDesc.Width) != width_ || static_cast<int>(dd.ModeDesc.Height) != height_) return false;
    dup_ = nd;
    return true;
  }

 private:
  ComPtr<IDXGIOutput> output_;
  ComPtr<IDXGIOutputDuplication> dup_;
  ComPtr<ID3D11Texture2D> copy_;
  int width_ = 0, height_ = 0;
  const char* api_ = "DDA";
};

}  // namespace

std::vector<DisplayInfo> EnumerateDisplays() {
  std::vector<DisplayInfo> v;
  for (auto& r : EnumOutputs()) v.push_back(r.info);
  return v;
}

bool CreateD3DDevice(IDXGIAdapter1* adapter, ComPtr<ID3D11Device>* dev, ComPtr<ID3D11DeviceContext>* ctx) {
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                      D3D_FEATURE_LEVEL_10_0};
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
  HRESULT hr = E_FAIL;
  for (int attempt = 0; attempt < 2 && FAILED(hr); ++attempt) {
    hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                           levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, dev->ReleaseAndGetAddressOf(), nullptr,
                           ctx->ReleaseAndGetAddressOf());
    flags &= ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT;  // 部分虚拟显卡不支持视频标志，去掉再试
  }
  if (FAILED(hr)) {
    log::Error("D3D11CreateDevice 失败 {}", log::Hr(hr));
    return false;
  }
  // 编码器可能在别的线程用同一设备
  ComPtr<ID3D11Multithread> mt;
  if (SUCCEEDED(dev->Get()->QueryInterface(IID_PPV_ARGS(&mt)))) mt->SetMultithreadProtected(TRUE);
  return true;
}

std::unique_ptr<Capturer> CreateCapturer(int display_index, bool force_gdi) {
  auto outs = EnumOutputs();
  if (outs.empty()) {
    log::Warn("没有枚举到挂在桌面上的显示输出，改用 GDI");
    return CreateGdiCapturer(-1);
  }
  if (display_index < 0 || display_index >= static_cast<int>(outs.size())) display_index = 0;
  if (!force_gdi) {
    auto c = std::make_unique<DdaCapturer>();
    if (c->Init(outs[display_index])) return c;
  }
  return CreateGdiCapturer(display_index);
}

bool StillCurrent(const Capturer& cap, int display_index) {
  auto outs = EnumOutputs();
  if (outs.empty()) return true;  // 枚举不到（比如在安全桌面上）：别乱重建
  if (display_index < 0 || display_index >= static_cast<int>(outs.size())) display_index = 0;
  const DisplayInfo& now = outs[display_index].info;
  const DisplayInfo& was = cap.display();
  if (was.device_name.empty()) return true;  // GDI 兜底没记显示器
  return now.device_name == was.device_name && EqualRect(&now.desktop_rect, &was.desktop_rect);
}

}  // namespace rc::host
