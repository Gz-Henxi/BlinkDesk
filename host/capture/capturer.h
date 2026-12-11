#pragma once
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rc::host {

using Microsoft::WRL::ComPtr;

enum class CaptureResult {
  Ok,       // 有新画面，frame 有效
  Timeout,  // 超时内画面没变化
  Lost,     // 采集失效（切桌面、改分辨率、拔显示器），调用方应重建采集器
  Error,
};

struct CapturedFrame {
  ID3D11Texture2D* texture = nullptr;  // BGRA8，归采集器所有，下一次 Acquire 前有效
  uint64_t ts_us = 0;
  int width = 0;
  int height = 0;
};

struct DisplayInfo {
  int index = 0;
  std::wstring adapter_name;
  std::wstring device_name;  // \\.\DISPLAY1
  RECT desktop_rect{};       // 虚拟桌面坐标，用于输入映射
  int rotation = 1;          // DXGI_MODE_ROTATION
};

// 列出所有挂在适配器上的显示输出（DXGI 顺序）
std::vector<DisplayInfo> EnumerateDisplays();

class Capturer {
 public:
  virtual ~Capturer() = default;
  virtual const char* Name() const = 0;
  virtual CaptureResult Acquire(int timeout_ms, CapturedFrame* out) = 0;
  // 在同一个 D3D 设备上重新建桌面复制（编码器不用重建）。不支持或尺寸变了返回 false，调用方整个重建
  virtual bool Refresh() { return false; }
  ID3D11Device* device() const { return device_.Get(); }
  ID3D11DeviceContext* context() const { return context_.Get(); }
  IDXGIAdapter1* adapter() const { return adapter_.Get(); }
  const DisplayInfo& display() const { return display_; }

 protected:
  ComPtr<IDXGIAdapter1> adapter_;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  DisplayInfo display_;
};

// 依次尝试 DXGI Desktop Duplication（Output6→5→1），全部失败时用 GDI BitBlt 兜底（FR-201）
std::unique_ptr<Capturer> CreateCapturer(int display_index, bool force_gdi);

// 第 display_index 块显示器现在还是不是 cap 在采的那块（设备名、位置都一样）。布局变了返回 false
bool StillCurrent(const Capturer& cap, int display_index);

// 内部：创建在指定适配器上的 D3D11 设备
bool CreateD3DDevice(IDXGIAdapter1* adapter, ComPtr<ID3D11Device>* dev, ComPtr<ID3D11DeviceContext>* ctx);

}  // namespace rc::host
