#include "client/render/d3d11_renderer.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

#include "common/log.h"

namespace rc::client {

namespace {

const char kShader[] = R"(
cbuffer C : register(b0) { float2 uv_scale; float2 tex_size; };
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO vs_main(uint id : SV_VertexID) {
  VO o;
  float2 t = float2((id << 1) & 2, id & 2);
  o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
  o.uv = t * uv_scale;
  return o;
}
Texture2D<float> Y : register(t0);
Texture2D<float2> UV : register(t1);
SamplerState S : register(s0);
// 亮度用 Catmull-Rom 双三次插值（9 次双线性采样拼出 16 点）：缩放时文字边缘比双线性清楚，
// 1:1 时权重正好是 0/1/0，结果和原像素一样。色度仍用双线性（人眼对它不敏感）
float SampleY(float2 uv) {
  float2 p = uv * tex_size;
  float2 t1 = floor(p - 0.5) + 0.5;
  float2 f = p - t1;
  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  float2 w3 = f * f * (-0.5 + 0.5 * f);
  float2 w12 = w1 + w2;
  float2 t0 = (t1 - 1.0) / tex_size;
  float2 t3 = (t1 + 2.0) / tex_size;
  float2 t12 = (t1 + w2 / w12) / tex_size;
  float r = 0;
  r += Y.SampleLevel(S, float2(t0.x, t0.y), 0) * w0.x * w0.y;
  r += Y.SampleLevel(S, float2(t12.x, t0.y), 0) * w12.x * w0.y;
  r += Y.SampleLevel(S, float2(t3.x, t0.y), 0) * w3.x * w0.y;
  r += Y.SampleLevel(S, float2(t0.x, t12.y), 0) * w0.x * w12.y;
  r += Y.SampleLevel(S, float2(t12.x, t12.y), 0) * w12.x * w12.y;
  r += Y.SampleLevel(S, float2(t3.x, t12.y), 0) * w3.x * w12.y;
  r += Y.SampleLevel(S, float2(t0.x, t3.y), 0) * w0.x * w3.y;
  r += Y.SampleLevel(S, float2(t12.x, t3.y), 0) * w12.x * w3.y;
  r += Y.SampleLevel(S, float2(t3.x, t3.y), 0) * w3.x * w3.y;
  return r;
}
float4 ps_main(VO i) : SV_Target {
  // BT.709 有限范围 → RGB，与被控端编码约定一致
  float y = (SampleY(i.uv) - 16.0 / 255.0) * (255.0 / 219.0);
  float2 c = (UV.Sample(S, i.uv) - 128.0 / 255.0) * (255.0 / 224.0);
  float3 rgb = float3(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x);
  return float4(saturate(rgb), 1);
}
)";

struct Constants {
  float uv_scale[2];
  float tex_size[2];
};

}  // namespace

D3D11Renderer::~D3D11Renderer() {
  if (waitable_) CloseHandle(waitable_);
}

bool D3D11Renderer::Init(HWND hwnd) {
  hwnd_ = hwnd;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
                                 D3D11_SDK_VERSION, &dev_, nullptr, &ctx_);
  if (FAILED(hr)) {
    flags &= ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
                           D3D11_SDK_VERSION, &dev_, nullptr, &ctx_);
  }
  if (FAILED(hr)) {
    log::Warn("硬件 D3D11 设备创建失败 {}，改用 WARP 软件渲染", log::Hr(hr));
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
                           D3D11_SDK_VERSION, &dev_, nullptr, &ctx_);
    if (FAILED(hr)) return false;
  }
  ComPtr<ID3D11Multithread> mt;
  if (SUCCEEDED(dev_.As(&mt))) mt->SetMultithreadProtected(TRUE);  // MF 硬解会在内部线程用同一设备

  ComPtr<IDXGIDevice> dxgi_dev;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  dev_.As(&dxgi_dev);
  dxgi_dev->GetAdapter(&adapter);
  DXGI_ADAPTER_DESC ad{};
  adapter->GetDesc(&ad);
  adapter_name_ = log::Narrow(ad.Description);
  adapter->GetParent(IID_PPV_ARGS(&factory));

  ComPtr<IDXGIFactory5> f5;
  if (SUCCEEDED(factory.As(&f5))) {
    BOOL allow = FALSE;
    if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) tearing_ = allow;
  }

  RECT rc;
  GetClientRect(hwnd, &rc);
  sw_ = std::max<LONG>(1, rc.right - rc.left);
  sh_ = std::max<LONG>(1, rc.bottom - rc.top);
  DXGI_SWAP_CHAIN_DESC1 sd{};
  sd.Width = sw_;
  sd.Height = sh_;
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 2;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
  ComPtr<IDXGISwapChain1> sc1;
  hr = factory->CreateSwapChainForHwnd(dev_.Get(), hwnd, &sd, nullptr, nullptr, &sc1);
  if (FAILED(hr)) {
    log::Error("CreateSwapChainForHwnd 失败 {}", log::Hr(hr));
    return false;
  }
  factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
  sc1.As(&swap_);
  swap_->SetMaximumFrameLatency(1);
  waitable_ = swap_->GetFrameLatencyWaitableObject();

  ComPtr<ID3D11Texture2D> bb;
  swap_->GetBuffer(0, IID_PPV_ARGS(&bb));
  dev_->CreateRenderTargetView(bb.Get(), nullptr, &rtv_);
  if (!InitOverlay()) {
    log::Warn("参数浮层初始化失败，不显示浮层（不影响画面）");
    overlay_on_ = false;
  }

  UINT support = 0;
  nv12_srv_ok_ = SUCCEEDED(dev_->CheckFormatSupport(DXGI_FORMAT_NV12, &support)) &&
                 (support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) && (support & D3D11_FORMAT_SUPPORT_TEXTURE2D);

  D3D11_TEXTURE2D_DESC pd{};
  pd.Width = 2;
  pd.Height = 2;
  pd.MipLevels = 1;
  pd.ArraySize = 1;
  pd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  pd.SampleDesc.Count = 1;
  pd.Usage = D3D11_USAGE_STAGING;
  pd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  dev_->CreateTexture2D(&pd, nullptr, &probe_staging_);

  if (!CreateShaders()) return false;
  log::Info("渲染: D3D11 {} 撕裂(非 vsync)={} NV12 采样={}", adapter_name_, tearing_, nv12_srv_ok_);
  return true;
}

bool D3D11Renderer::CreateShaders() {
  ComPtr<ID3DBlob> vsb, psb, err;
  HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, "rc", nullptr, nullptr, "vs_main", "vs_4_0", 0, 0, &vsb, &err);
  if (FAILED(hr)) {
    log::Error("VS 编译失败: {}", err ? static_cast<const char*>(err->GetBufferPointer()) : "");
    return false;
  }
  hr = D3DCompile(kShader, sizeof(kShader) - 1, "rc", nullptr, nullptr, "ps_main", "ps_4_0", 0, 0, &psb, &err);
  if (FAILED(hr)) {
    log::Error("PS 编译失败: {}", err ? static_cast<const char*>(err->GetBufferPointer()) : "");
    return false;
  }
  dev_->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_);
  dev_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_);
  D3D11_SAMPLER_DESC s{};
  s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  s.MaxLOD = D3D11_FLOAT32_MAX;
  dev_->CreateSamplerState(&s, &sampler_);
  D3D11_BUFFER_DESC b{};
  b.ByteWidth = sizeof(Constants);
  b.Usage = D3D11_USAGE_DEFAULT;
  b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  dev_->CreateBuffer(&b, nullptr, &cb_);
  return vs_ && ps_ && sampler_ && cb_;
}

bool D3D11Renderer::EnsureSwapChainSize() {
  // 窗口最小化或正在关闭时不要动交换链（实机：关窗口时 ResizeBuffers 0x80070057、Present 0x887A0001）
  if (!IsWindow(hwnd_) || IsIconic(hwnd_)) return false;
  RECT rc;
  if (!GetClientRect(hwnd_, &rc)) return false;
  int w = std::max<LONG>(1, rc.right - rc.left), h = std::max<LONG>(1, rc.bottom - rc.top);
  if (w == sw_ && h == sh_) return true;
  if (d2d_ctx_) d2d_ctx_->SetTarget(nullptr);  // D2D 还引用着旧后缓冲时 ResizeBuffers 会失败
  d2d_target_.Reset();
  rtv_.Reset();
  ctx_->OMSetRenderTargets(0, nullptr, nullptr);
  ctx_->Flush();
  UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
  HRESULT hr = swap_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, flags);
  if (FAILED(hr)) {
    log::Warn("ResizeBuffers 失败 {}", log::Hr(hr));
    return false;
  }
  sw_ = w;
  sh_ = h;
  ComPtr<ID3D11Texture2D> bb;
  swap_->GetBuffer(0, IID_PPV_ARGS(&bb));
  dev_->CreateRenderTargetView(bb.Get(), nullptr, &rtv_);
  return true;
}

bool D3D11Renderer::EnsureTextures(int w, int h, bool gpu) {
  bool use_nv12 = gpu && nv12_srv_ok_;
  if (w == tex_w_ && h == tex_h_ && use_nv12 == cur_gpu_ && (ysrv_ || !w)) return true;
  nv12_.Reset();
  ytex_.Reset();
  uvtex_.Reset();
  readback_.Reset();
  ysrv_.Reset();
  uvsrv_.Reset();
  tex_w_ = w;
  tex_h_ = h;
  cur_gpu_ = use_nv12;
  D3D11_TEXTURE2D_DESC td{};
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (use_nv12) {
    td.Width = w;
    td.Height = h;
    td.Format = DXGI_FORMAT_NV12;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &nv12_))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_R8_UNORM;
    dev_->CreateShaderResourceView(nv12_.Get(), &sv, &ysrv_);
    sv.Format = DXGI_FORMAT_R8G8_UNORM;
    dev_->CreateShaderResourceView(nv12_.Get(), &sv, &uvsrv_);
  } else {
    td.Width = w;
    td.Height = h;
    td.Format = DXGI_FORMAT_R8_UNORM;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &ytex_))) return false;
    td.Width = w / 2;
    td.Height = h / 2;
    td.Format = DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &uvtex_))) return false;
    dev_->CreateShaderResourceView(ytex_.Get(), nullptr, &ysrv_);
    dev_->CreateShaderResourceView(uvtex_.Get(), nullptr, &uvsrv_);
    if (gpu) {
      // 显卡能硬解但不能直接采样 NV12：回读到 CPU 再上传（慢，仅兜底）
      D3D11_TEXTURE2D_DESC rd = td;
      rd.Width = w;
      rd.Height = h;
      rd.Format = DXGI_FORMAT_NV12;
      rd.Usage = D3D11_USAGE_STAGING;
      rd.BindFlags = 0;
      rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      dev_->CreateTexture2D(&rd, nullptr, &readback_);
      log::Warn("显卡不支持 NV12 采样，硬解结果走 CPU 回读");
    }
  }
  return ysrv_ && uvsrv_;
}

bool D3D11Renderer::WaitReady(int timeout_ms) {
  if (!waitable_) return true;
  return WaitForSingleObjectEx(waitable_, static_cast<DWORD>(timeout_ms), TRUE) == WAIT_OBJECT_0;
}

bool D3D11Renderer::Upload(const DecodedFrame& f) {
  if (!EnsureTextures(f.coded_width, f.coded_height, f.gpu)) return false;
  if (f.gpu && cur_gpu_) {
    ctx_->CopySubresourceRegion(nv12_.Get(), 0, 0, 0, 0, f.texture, f.subresource, nullptr);
  } else if (f.gpu) {
    ctx_->CopySubresourceRegion(readback_.Get(), 0, 0, 0, 0, f.texture, f.subresource, nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(readback_.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    auto* base = static_cast<const uint8_t*>(m.pData);
    ctx_->UpdateSubresource(ytex_.Get(), 0, nullptr, base, m.RowPitch, 0);
    ctx_->UpdateSubresource(uvtex_.Get(), 0, nullptr, base + static_cast<size_t>(m.RowPitch) * tex_h_, m.RowPitch, 0);
    ctx_->Unmap(readback_.Get(), 0);
  } else {
    ctx_->UpdateSubresource(ytex_.Get(), 0, nullptr, f.y, f.y_pitch, 0);
    ctx_->UpdateSubresource(uvtex_.Get(), 0, nullptr, f.uv, f.uv_pitch, 0);
  }
  has_frame_ = true;
  return true;
}

void D3D11Renderer::Draw(int visible_w, int visible_h) {
  EnsureSwapChainSize();
  if (!rtv_) return;  // 交换链调整失败（窗口在关）时不画
  const float black[4] = {0, 0, 0, 1};
  ctx_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
  ctx_->ClearRenderTargetView(rtv_.Get(), black);
  if (!has_frame_ || visible_w <= 0 || visible_h <= 0) return;
  probe_ref_w_ = visible_w;
  probe_ref_h_ = visible_h;

  // 常驻标签栏占掉上面一条，画面画在下面
  int top = 0;
  AcquireSRWLockShared(&toolbar_lock_);
  if (toolbar_.visible && toolbar_.docked) top = std::clamp<int>(toolbar_.bar.bottom, 0, sh_ - 1);
  ReleaseSRWLockShared(&toolbar_lock_);
  const int aw = sw_, ah = std::max(1, sh_ - top);
  int dw, dh, left, vtop;
  if (fit_) {  // 适应窗口：保持比例缩放（2K 画面在 1080P 屏上完整显示）
    const double s = std::min(static_cast<double>(aw) / visible_w, static_cast<double>(ah) / visible_h);
    dw = std::max(1, static_cast<int>(visible_w * s));
    dh = std::max(1, static_cast<int>(visible_h * s));
    left = (aw - dw) / 2;
    vtop = top + (ah - dh) / 2;
  } else {  // 原始大小：1 像素对 1 像素，放不下的部分跟着鼠标平移
    dw = visible_w;
    dh = visible_h;
    left = dw <= aw ? (aw - dw) / 2 : -static_cast<int>((dw - aw) * pan_x_.load() + 0.5f);
    vtop = top + (dh <= ah ? (ah - dh) / 2 : -static_cast<int>((dh - ah) * pan_y_.load() + 0.5f));
  }
  RECT vr{left, vtop, left + dw, vtop + dh};
  AcquireSRWLockExclusive(&rect_lock_);
  video_rect_ = vr;
  ReleaseSRWLockExclusive(&rect_lock_);

  D3D11_VIEWPORT vp{static_cast<float>(vr.left), static_cast<float>(vr.top), static_cast<float>(dw),
                    static_cast<float>(dh), 0, 1};
  ctx_->RSSetViewports(1, &vp);
  Constants c{{static_cast<float>(visible_w) / tex_w_, static_cast<float>(visible_h) / tex_h_},
              {static_cast<float>(tex_w_), static_cast<float>(tex_h_)}};
  ctx_->UpdateSubresource(cb_.Get(), 0, nullptr, &c, 0, 0);
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx_->IASetInputLayout(nullptr);
  ctx_->VSSetShader(vs_.Get(), nullptr, 0);
  ctx_->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
  ctx_->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());  // 像素着色器也要（双三次插值用纹理尺寸），内部版本 30 漏了，颜色全乱
  ctx_->PSSetShader(ps_.Get(), nullptr, 0);
  ID3D11ShaderResourceView* srvs[2] = {ysrv_.Get(), uvsrv_.Get()};
  ctx_->PSSetShaderResources(0, 2, srvs);
  ctx_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
  ctx_->Draw(3, 0);
  ID3D11ShaderResourceView* none[2] = {};
  ctx_->PSSetShaderResources(0, 2, none);
}

bool D3D11Renderer::ReadProbe(int src_x, int src_y, bool* white) {
  RECT vr = video_rect();
  int vw = vr.right - vr.left, vh = vr.bottom - vr.top;
  if (vw <= 2 || vh <= 2 || !probe_staging_) return false;
  // 画面像素坐标 → 后缓冲坐标（只需要比例，visible 尺寸由调用方保证与 Draw 一致）
  int x = vr.left + src_x * vw / std::max(1, probe_ref_w_);
  int y = vr.top + src_y * vh / std::max(1, probe_ref_h_);
  ComPtr<ID3D11Texture2D> bb;
  swap_->GetBuffer(0, IID_PPV_ARGS(&bb));
  D3D11_BOX box{static_cast<UINT>(x), static_cast<UINT>(y), 0, static_cast<UINT>(x + 2), static_cast<UINT>(y + 2), 1};
  ctx_->CopySubresourceRegion(probe_staging_.Get(), 0, 0, 0, 0, bb.Get(), 0, &box);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(ctx_->Map(probe_staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
  auto* p = static_cast<const uint8_t*>(m.pData);
  int luma = (p[0] + p[1] + p[2]) / 3;  // 左上一个像素足够：色块是纯黑或纯白
  ctx_->Unmap(probe_staging_.Get(), 0);
  *white = luma > 128;
  return true;
}

bool D3D11Renderer::InitOverlay() {
  D2D1_FACTORY_OPTIONS fo{};
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &fo,
                               reinterpret_cast<void**>(d2d_factory_.GetAddressOf()))))
    return false;
  ComPtr<IDXGIDevice> dxgi_dev;
  if (FAILED(dev_.As(&dxgi_dev)) || FAILED(d2d_factory_->CreateDevice(dxgi_dev.Get(), &d2d_dev_)) ||
      FAILED(d2d_dev_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_ctx_)))
    return false;
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dw_factory_.GetAddressOf()))))
    return false;
  // 风格 A「深色电竞」（用户选定）：深色半透明底 + 青色强调
  if (FAILED(dw_factory_->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                           DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"zh-cn",
                                           &text_format_)))
    return false;
  // 标签栏改常规字重（微软雅黑没有半粗，半粗会变成粗体，看着重）
  if (FAILED(dw_factory_->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                           DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"zh-cn",
                                           &tool_format_)))
    return false;
  tool_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  tool_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  // 标题栏的 最小化 / 最大化 / 关闭 图标（Windows 10 自带字体；建不出来就退回普通字体）
  if (SUCCEEDED(dw_factory_->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 10.0f, L"zh-cn",
                                              &icon_format_))) {
    icon_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    icon_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  d2d_ctx_->CreateSolidColorBrush(D2D1::ColorF(0x0a0c10, 0.78f), &bg_brush_);
  d2d_ctx_->CreateSolidColorBrush(D2D1::ColorF(0x9ff6ff, 0.95f), &fg_brush_);
  d2d_ctx_->CreateSolidColorBrush(D2D1::ColorF(0x00e5ff, 1.0f), &accent_brush_);
  return bg_brush_ && fg_brush_ && accent_brush_;
}

void D3D11Renderer::SetOverlayText(std::wstring text) {
  AcquireSRWLockExclusive(&overlay_lock_);
  overlay_text_ = std::move(text);
  ReleaseSRWLockExclusive(&overlay_lock_);
}

void D3D11Renderer::SetSide(const SideInfo& s) {
  AcquireSRWLockExclusive(&overlay_lock_);
  side_ = s;
  if (!s.show) side_handle_r_ = side_panel_r_ = side_close_r_ = side_cancel_r_ = {};
  if (!s.open) side_panel_r_ = side_close_r_ = side_cancel_r_ = {};
  if (s.open) side_handle_r_ = {};
  if (!s.cancel) side_cancel_r_ = {};
  ReleaseSRWLockExclusive(&overlay_lock_);
}

namespace {
bool InRect(const D2D1_RECT_F& r, POINT pt) {
  return r.right > r.left && pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}
}  // namespace

D3D11Renderer::SideHit D3D11Renderer::HitSide(POINT pt) {
  AcquireSRWLockShared(&overlay_lock_);
  SideHit h = SideHit::None;
  if (side_.show) {
    if (InRect(side_close_r_, pt)) h = SideHit::Close;
    else if (side_.cancel && InRect(side_cancel_r_, pt)) h = SideHit::Cancel;
    else if (InRect(side_handle_r_, pt)) h = SideHit::Handle;
    else if (InRect(side_panel_r_, pt)) h = SideHit::Body;
  }
  ReleaseSRWLockShared(&overlay_lock_);
  return h;
}

// 文件传输侧边栏：贴着画面右边、上下居中。收起 = 小把手（‹ + 竖向进度条）；展开 = 面板
void D3D11Renderer::DrawSide(const SideInfo& s) {
  const float k = GetDpiForWindow(hwnd_) / 96.0f;
  if (k != side_fmt_scale_) {
    side_head_fmt_.Reset();
    side_body_fmt_.Reset();
    side_icon_fmt_.Reset();
    dw_factory_->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, 14.0f * k, L"zh-cn", &side_head_fmt_);
    dw_factory_->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, 12.5f * k, L"zh-cn", &side_body_fmt_);
    if (SUCCEEDED(dw_factory_->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.0f * k, L"zh-cn",
                                                &side_icon_fmt_))) {
      side_icon_fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
      side_icon_fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    side_fmt_scale_ = k;
  }
  if (!side_head_fmt_ || !side_body_fmt_) return;
  const RECT vr = video_rect();
  const float top = static_cast<float>(std::max<LONG>(vr.top, 0)), bottom = static_cast<float>(std::min<LONG>(vr.bottom, sh_));
  const float right = static_cast<float>(std::min<LONG>(vr.right, sw_));
  if (bottom - top < 120.0f * k || right < 320.0f * k) return;
  // 放在画面右边偏下（底边留 10%），被控端的侧边栏在对方主屏右边偏上，在画面里两个错开、不互相挡
  const float bottom_gap = std::max(16.0f * k, (bottom - top) * 0.10f);
  const float cy = std::max((top + bottom) / 2, bottom - bottom_gap - 46.0f * k);  // 小把手中心（高 92）
  const D2D1::ColorF state_color = s.state == 2 ? D2D1::ColorF(0xff5c7a, 1.0f) : D2D1::ColorF(0x00e5ff, 1.0f);
  ComPtr<ID2D1SolidColorBrush> b;
  d2d_ctx_->CreateSolidColorBrush(D2D1::ColorF(0x0c0e13, 0.92f), &b);
  if (!b) return;
  D2D1_RECT_F handle{}, panel{}, close{}, cancel{};
  // 图标字（Segoe MDL2 Assets）；没有这个字体就用普通符号
  auto icon = [&](const wchar_t* mdl2, const wchar_t* fallback, const D2D1_RECT_F& r, const D2D1::ColorF& c) {
    b->SetColor(c);
    if (side_icon_fmt_) {
      d2d_ctx_->DrawTextW(mdl2, 1, side_icon_fmt_.Get(), r, b.Get());
    } else {
      ComPtr<IDWriteTextLayout> l;
      if (SUCCEEDED(dw_factory_->CreateTextLayout(fallback, 1, side_body_fmt_.Get(), r.right - r.left, r.bottom - r.top, &l))) {
        l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        l->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        d2d_ctx_->DrawTextLayout(D2D1::Point2F(r.left, r.top), l.Get(), b.Get());
      }
    }
  };

  if (!s.open) {
    const float w = 22.0f * k, h = 92.0f * k;
    handle = D2D1::RectF(right - w, cy - h / 2, right, cy + h / 2);
    b->SetColor(D2D1::ColorF(0x0c0e13, 0.88f));
    d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(handle.left, handle.top, right + 10.0f * k, handle.bottom),
                                                     8.0f * k, 8.0f * k), b.Get());
    icon(L"\xE76B", L"<", D2D1::RectF(handle.left, handle.top + 4.0f * k, right, handle.top + 26.0f * k),
         D2D1::ColorF(0xe6eaf2, 1.0f));
    // 竖向进度条：从下往上涨；完成 = 满格青色，失败 / 取消 = 满格红色
    const float bx = (handle.left + handle.right) / 2 - 2.0f * k, y0 = handle.top + 30.0f * k, y1 = handle.bottom - 10.0f * k;
    const float f = s.state != 0 ? 1.0f : std::clamp(s.frac, 0.0f, 1.0f);
    b->SetColor(D2D1::ColorF(state_color.r, state_color.g, state_color.b, 0.25f));
    d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, y0, bx + 4.0f * k, y1), 2.0f * k, 2.0f * k), b.Get());
    b->SetColor(state_color);
    d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, y1 - (y1 - y0) * f, bx + 4.0f * k, y1), 2.0f * k, 2.0f * k),
                                   b.Get());
  } else {
    const float pad = 14.0f * k, w = 292.0f * k, text_w = w - pad * 2 - 30.0f * k;
    auto layout = [&](const std::wstring& t, IDWriteTextFormat* f, float maxw) {
      ComPtr<IDWriteTextLayout> l;
      if (!t.empty()) dw_factory_->CreateTextLayout(t.c_str(), static_cast<UINT32>(t.size()), f, maxw, 400.0f * k, &l);
      return l;
    };
    auto height = [](IDWriteTextLayout* l) {
      DWRITE_TEXT_METRICS tm{};
      if (l) l->GetMetrics(&tm);
      return l ? tm.height : 0.0f;
    };
    ComPtr<IDWriteTextLayout> lh = layout(s.head, side_head_fmt_.Get(), text_w);
    ComPtr<IDWriteTextLayout> l1 = layout(s.line1, side_body_fmt_.Get(), w - pad * 2);
    ComPtr<IDWriteTextLayout> l2 = layout(s.line2, side_body_fmt_.Get(), w - pad * 2);
    const float hh = std::max(height(lh.Get()), 22.0f * k);
    float h = pad + hh;
    if (l1) h += 6.0f * k + height(l1.Get());
    if (s.frac >= 0) h += 10.0f * k + 4.0f * k;
    if (l2) h += 6.0f * k + height(l2.Get());
    if (s.cancel) h += 12.0f * k + 30.0f * k;
    h += pad;
    panel = D2D1::RectF(right - w, std::max(top + 4.0f * k, bottom - bottom_gap - h), right, 0);  // 底边对齐小把手的底边
    panel.bottom = panel.top + h;
    b->SetColor(D2D1::ColorF(0x0c0e13, 0.94f));
    d2d_ctx_->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(panel.left, panel.top, right + 12.0f * k, panel.bottom), 10.0f * k, 10.0f * k), b.Get());
    b->SetColor(state_color);  // 左边一道竖条（青 = 正常，红 = 出错 / 取消）
    d2d_ctx_->FillRectangle(D2D1::RectF(panel.left, panel.top + 10.0f * k, panel.left + 3.0f * k, panel.bottom - 10.0f * k), b.Get());
    float y = panel.top + pad;
    const float x = panel.left + pad;
    if (lh) {
      b->SetColor(state_color);
      d2d_ctx_->DrawTextLayout(D2D1::Point2F(x, y), lh.Get(), b.Get());
    }
    // 右上角「收起」：›
    close = D2D1::RectF(right - pad - 26.0f * k + 4.0f * k, y - 3.0f * k, right - pad + 4.0f * k, y + 23.0f * k);
    b->SetColor(D2D1::ColorF(0xffffff, 0.08f));
    d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(close, 6.0f * k, 6.0f * k), b.Get());
    icon(L"\xE76C", L">", close, D2D1::ColorF(0xe6eaf2, 1.0f));
    y += hh;
    if (l1) {
      y += 6.0f * k;
      b->SetColor(D2D1::ColorF(0xe6eaf2, 1.0f));
      d2d_ctx_->DrawTextLayout(D2D1::Point2F(x, y), l1.Get(), b.Get());
      y += height(l1.Get());
    }
    if (s.frac >= 0) {
      y += 10.0f * k;
      const float bw = w - pad * 2;
      b->SetColor(D2D1::ColorF(state_color.r, state_color.g, state_color.b, 0.22f));
      d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + bw, y + 4.0f * k), 2.0f * k, 2.0f * k), b.Get());
      b->SetColor(state_color);
      d2d_ctx_->FillRoundedRectangle(
          D2D1::RoundedRect(D2D1::RectF(x, y, x + bw * std::clamp(s.frac, 0.0f, 1.0f), y + 4.0f * k), 2.0f * k, 2.0f * k), b.Get());
      y += 4.0f * k;
    }
    if (l2) {
      y += 6.0f * k;
      b->SetColor(D2D1::ColorF(0x8b93a7, 1.0f));
      d2d_ctx_->DrawTextLayout(D2D1::Point2F(x, y), l2.Get(), b.Get());
      y += height(l2.Get());
    }
    if (s.cancel) {  // 右下角「取消」，红字描边
      y += 12.0f * k;
      cancel = D2D1::RectF(right - pad - 80.0f * k, y, right - pad, y + 30.0f * k);
      b->SetColor(D2D1::ColorF(0xff5c7a, 0.12f));
      d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(cancel, 6.0f * k, 6.0f * k), b.Get());
      b->SetColor(D2D1::ColorF(0xff5c7a, 1.0f));
      d2d_ctx_->DrawRoundedRectangle(D2D1::RoundedRect(cancel, 6.0f * k, 6.0f * k), b.Get(), 1.0f * k);
      ComPtr<IDWriteTextLayout> cl = layout(L"取消", side_body_fmt_.Get(), cancel.right - cancel.left);
      if (cl) {
        cl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        cl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        cl->SetMaxHeight(cancel.bottom - cancel.top);
        d2d_ctx_->DrawTextLayout(D2D1::Point2F(cancel.left, cancel.top), cl.Get(), b.Get());
      }
    }
  }
  AcquireSRWLockExclusive(&overlay_lock_);
  if (side_.show && side_.open == s.open) {  // 画的这一会儿又被收起 / 隐藏了：不记旧位置
    side_handle_r_ = handle;
    side_panel_r_ = panel;
    side_close_r_ = close;
    side_cancel_r_ = s.cancel ? cancel : D2D1_RECT_F{};
  }
  ReleaseSRWLockExclusive(&overlay_lock_);
}

void D3D11Renderer::SetToolbar(const Toolbar& tb) {
  AcquireSRWLockExclusive(&toolbar_lock_);
  toolbar_ = tb;
  ReleaseSRWLockExclusive(&toolbar_lock_);
}

void D3D11Renderer::DrawOverlay() {
  if (!d2d_ctx_) return;
  std::wstring text;
  if (overlay_on_) {
    AcquireSRWLockShared(&overlay_lock_);
    text = overlay_text_;
    ReleaseSRWLockShared(&overlay_lock_);
  }
  Toolbar tb;
  AcquireSRWLockShared(&toolbar_lock_);
  tb = toolbar_;
  ReleaseSRWLockShared(&toolbar_lock_);
  AcquireSRWLockShared(&overlay_lock_);
  const SideInfo side = side_;
  ReleaseSRWLockShared(&overlay_lock_);
  if (text.empty() && !tb.visible && !side.show) return;

  if (!d2d_target_) {
    ComPtr<IDXGISurface> surf;
    if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&surf)))) return;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (FAILED(d2d_ctx_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &d2d_target_))) return;
  }
  d2d_ctx_->SetTarget(d2d_target_.Get());
  d2d_ctx_->BeginDraw();

  // 参数面板：画面左下角，深色半透明 + 左边一道青色竖条
  if (!text.empty()) {
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(dw_factory_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), text_format_.Get(),
                                                600.0f, 600.0f, &layout))) {
      DWRITE_TEXT_METRICS tm{};
      layout->GetMetrics(&tm);
      RECT vr = video_rect();
      const float pad = 9.0f, w = tm.width + pad * 2 + 3.0f, h = tm.height + pad * 2;
      const float x = static_cast<float>(std::max<LONG>(vr.left, 0)) + 12.0f,
                  y = static_cast<float>(std::min<LONG>(vr.bottom, sh_)) - 12.0f - h;
      d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), 8.0f, 8.0f), bg_brush_.Get());
      accent_brush_->SetOpacity(1.0f);
      d2d_ctx_->FillRectangle(D2D1::RectF(x, y + 6.0f, x + 3.0f, y + h - 6.0f), accent_brush_.Get());
      d2d_ctx_->DrawTextLayout(D2D1::Point2F(x + pad + 3.0f, y + pad), layout.Get(), fg_brush_.Get());
    }
  }

  if (side.show) DrawSide(side);  // 文件传输侧边栏

  // 全屏收起时顶部正中的小把手：平时淡淡一条，鼠标停上去变亮青色
  if (!tb.visible && tb.handle && tb.handle_r.right > tb.handle_r.left) {
    const D2D1_RECT_F hr = D2D1::RectF(static_cast<float>(tb.handle_r.left), static_cast<float>(tb.handle_r.top) - 4.0f,
                                       static_cast<float>(tb.handle_r.right), static_cast<float>(tb.handle_r.bottom));
    ComPtr<ID2D1SolidColorBrush> hb;
    d2d_ctx_->CreateSolidColorBrush(D2D1::ColorF(0x0c0e13, tb.handle_hover ? 0.9f : 0.55f), &hb);
    d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(hr, 4.0f, 4.0f), hb.Get());
    accent_brush_->SetOpacity(tb.handle_hover ? 1.0f : 0.45f);
    const float inset = (hr.right - hr.left) * 0.25f;
    d2d_ctx_->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(hr.left + inset, hr.bottom - 3.0f, hr.right - inset, hr.bottom - 1.5f), 1.0f, 1.0f),
        accent_brush_.Get());
    accent_brush_->SetOpacity(1.0f);
  }

  // 顶部标签栏：整条深色底（常驻时不透明，全屏时半透明盖在画面上）+ 底边一道青色细线；
  // 左边标签：当前屏青字 + 深色底 + 底部青色短线；右边按钮：选中项青色底、悬停浅色底、「断开」红字
  if (tb.visible) {
    const D2D1_RECT_F br = D2D1::RectF(static_cast<float>(tb.bar.left), static_cast<float>(tb.bar.top),
                                       static_cast<float>(tb.bar.right), static_cast<float>(tb.bar.bottom));
    ComPtr<ID2D1SolidColorBrush> b;
    d2d_ctx_->CreateSolidColorBrush(D2D1::ColorF(0x0c0e13, tb.docked ? 1.0f : 0.9f), &b);
    d2d_ctx_->FillRectangle(br, b.Get());
    accent_brush_->SetOpacity(0.28f);
    d2d_ctx_->FillRectangle(D2D1::RectF(br.left, br.bottom - 1.0f, br.right, br.bottom), accent_brush_.Get());
    for (const auto& it : tb.items) {
      const D2D1_RECT_F r = D2D1::RectF(static_cast<float>(it.r.left), static_cast<float>(it.r.top),
                                        static_cast<float>(it.r.right), static_cast<float>(it.r.bottom));
      if (it.icon) {  // 标题栏按钮：悬停整块变亮，关闭悬停变红（和 Windows / Edge 一样）
        if (it.hover) {
          b->SetColor(it.id == ToolId::CloseWin ? D2D1::ColorF(0xe81123, 1.0f) : D2D1::ColorF(0xffffff, 0.10f));
          d2d_ctx_->FillRectangle(r, b.Get());
        }
        b->SetColor(D2D1::ColorF(0xe6eaf2, 1.0f));
        IDWriteTextFormat* f = icon_format_ ? icon_format_.Get() : tool_format_.Get();
        d2d_ctx_->DrawTextW(it.text.c_str(), static_cast<UINT32>(it.text.size()), f, r, b.Get());
        continue;
      }
      if (it.id == ToolId::Tab && it.on) {
        b->SetColor(D2D1::ColorF(0x1b2230, 1.0f));
        d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(r, 7.0f, 7.0f), b.Get());
        accent_brush_->SetOpacity(1.0f);
        d2d_ctx_->FillRectangle(D2D1::RectF(r.left + 14.0f, r.bottom - 2.5f, r.right - 14.0f, r.bottom), accent_brush_.Get());
      } else if (it.on) {
        accent_brush_->SetOpacity(0.16f);
        d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(r, 7.0f, 7.0f), accent_brush_.Get());
      } else if (it.hover && it.clickable) {
        b->SetColor(D2D1::ColorF(0xffffff, 0.09f));
        d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(r, 7.0f, 7.0f), b.Get());
      }
      b->SetColor(it.danger ? D2D1::ColorF(0xff5c7a, 1.0f)
                            : it.on ? D2D1::ColorF(0x5ff0ff, 1.0f) : D2D1::ColorF(0xc9d1e3, 1.0f));
      D2D1_RECT_F tr = r;
      if (it.has_close) tr.right = static_cast<float>(it.close_r.left) + 2.0f;  // 文字让出右边的 ×
      d2d_ctx_->DrawTextW(it.text.c_str(), static_cast<UINT32>(it.text.size()), tool_format_.Get(), tr, b.Get());
      if (it.has_close) {  // 标签上的 ×：当前标签、鼠标停着的标签才显示，停在 × 上有圆底
        const D2D1_RECT_F cr = D2D1::RectF(static_cast<float>(it.close_r.left), static_cast<float>(it.close_r.top),
                                           static_cast<float>(it.close_r.right), static_cast<float>(it.close_r.bottom));
        if (it.close_hover) {
          b->SetColor(D2D1::ColorF(0xffffff, 0.16f));
          d2d_ctx_->FillRoundedRectangle(D2D1::RoundedRect(cr, 4.0f, 4.0f), b.Get());
        }
        if (it.on || it.hover || it.close_hover) {
          const float cx = (cr.left + cr.right) / 2, cy = (cr.top + cr.bottom) / 2, k = (cr.right - cr.left) * 0.22f;
          b->SetColor(it.close_hover ? D2D1::ColorF(0xffffff, 1.0f) : D2D1::ColorF(0x8b93a7, 1.0f));
          d2d_ctx_->DrawLine(D2D1::Point2F(cx - k, cy - k), D2D1::Point2F(cx + k, cy + k), b.Get(), 1.4f);
          d2d_ctx_->DrawLine(D2D1::Point2F(cx - k, cy + k), D2D1::Point2F(cx + k, cy - k), b.Get(), 1.4f);
        }
      }
    }
    accent_brush_->SetOpacity(1.0f);
  }

  HRESULT hr = d2d_ctx_->EndDraw();
  d2d_ctx_->SetTarget(nullptr);
  if (hr == D2DERR_RECREATE_TARGET) d2d_target_.Reset();
}

void D3D11Renderer::Present() {
  if (!rtv_ || !IsWindow(hwnd_) || IsIconic(hwnd_)) return;
  DrawOverlay();
  HRESULT hr = swap_->Present(0, tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
  if (FAILED(hr)) log::Warn("Present 失败 {}", log::Hr(hr));
}

RECT D3D11Renderer::video_rect() const {
  AcquireSRWLockShared(&rect_lock_);
  RECT r = video_rect_;
  ReleaseSRWLockShared(&rect_lock_);
  return r;
}

}  // namespace rc::client
