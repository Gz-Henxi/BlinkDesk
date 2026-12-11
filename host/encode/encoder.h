#pragma once
#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rc::host {

enum class EncoderKind : uint8_t { None = 0, Nvenc = 1, OpenH264 = 2 };
const char* EncoderName(EncoderKind k);

struct EncodeParams {
  int width = 0;
  int height = 0;
  int fps = 60;
  uint32_t bitrate_kbps = 8100;  // FR-204 起点（start = max = 8100）
};

class Encoder {
 public:
  virtual ~Encoder() = default;
  virtual EncoderKind kind() const = 0;
  // bgra：采集器给的 BGRA8 纹理。输出 Annex-B 码流（带起始码），每个 IDR 前都带 SPS/PPS。
  // 编码器主动跳帧时返回 true 且 out 为空。
  virtual bool Encode(ID3D11Texture2D* bgra, bool force_idr, std::vector<uint8_t>* out, bool* is_key) = 0;
  virtual void SetBitrate(uint32_t kbps) = 0;
};

// NVENC 优先，失败回落 OpenH264（FR-202，M1 只做这两种）
// prefer: "auto" / "nvenc" / "openh264"
std::unique_ptr<Encoder> CreateEncoder(const std::string& prefer, ID3D11Device* dev, ID3D11DeviceContext* ctx,
                                       IDXGIAdapter1* adapter, const EncodeParams& p);

std::unique_ptr<Encoder> CreateNvencEncoder(ID3D11Device* dev, const EncodeParams& p);
std::unique_ptr<Encoder> CreateOpenH264Encoder(ID3D11Device* dev, ID3D11DeviceContext* ctx, const EncodeParams& p);

// 供 OpenH264 路径和测试使用：BGRA → I420，BT.709 有限范围
void BgraToI420(const uint8_t* bgra, int stride, int w, int h, uint8_t* y, uint8_t* u, uint8_t* v);

}  // namespace rc::host
