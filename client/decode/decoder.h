#pragma once
#include <d3d11.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace rc::client {

// 解码输出：要么是 GPU 上的 NV12 纹理（硬解），要么是 CPU 内存里的 NV12（软解）
struct DecodedFrame {
  bool gpu = false;
  // GPU
  ID3D11Texture2D* texture = nullptr;
  UINT subresource = 0;
  // CPU
  const uint8_t* y = nullptr;
  int y_pitch = 0;
  const uint8_t* uv = nullptr;
  int uv_pitch = 0;
  // 纹理/缓冲的编码尺寸（可能按 16 对齐，比画面大）
  int coded_width = 0;
  int coded_height = 0;
};

class Decoder {
 public:
  virtual ~Decoder() = default;
  virtual const char* Name() const = 0;
  // data 为 Annex-B 整帧。每解出一帧调用一次 on_frame（通常 0 或 1 次）。返回 false 表示解码器坏了，需要重建。
  virtual bool Decode(const uint8_t* data, size_t size, const std::function<void(const DecodedFrame&)>& on_frame) = 0;
};

// Media Foundation H.264 解码器。hw=true 时尝试 DXVA 硬解（输出 GPU 纹理），失败返回 nullptr
std::unique_ptr<Decoder> CreateMfDecoder(ID3D11Device* dev, bool hw);
std::unique_ptr<Decoder> CreateOpenH264Decoder();

// prefer: auto（MF 硬解 → MF 软解 → OpenH264）/ mf-hw / mf-sw / openh264
std::unique_ptr<Decoder> CreateDecoder(const std::string& prefer, ID3D11Device* dev);

}  // namespace rc::client
