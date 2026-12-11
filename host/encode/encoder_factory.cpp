#include <dxgi.h>

#include "common/log.h"
#include "host/encode/encoder.h"

namespace rc::host {

const char* EncoderName(EncoderKind k) {
  switch (k) {
    case EncoderKind::Nvenc: return "NVENC";
    case EncoderKind::OpenH264: return "OpenH264";
    default: return "none";
  }
}

std::unique_ptr<Encoder> CreateEncoder(const std::string& prefer, ID3D11Device* dev, ID3D11DeviceContext* ctx,
                                       IDXGIAdapter1* adapter, const EncodeParams& p) {
  bool nvidia = false;
  if (adapter) {
    DXGI_ADAPTER_DESC1 d{};
    adapter->GetDesc1(&d);
    nvidia = d.VendorId == 0x10DE;
  }
  if (prefer != "openh264" && (nvidia || prefer == "nvenc")) {
    if (auto e = CreateNvencEncoder(dev, p)) return e;
    if (prefer == "nvenc") {
      log::Error("指定了 --encoder nvenc 但 NVENC 不可用");
      return nullptr;
    }
    log::Warn("NVENC 不可用，回落 OpenH264");
  }
  // TODO(M6)：QSV、AMF（FR-202 全量）
  return CreateOpenH264Encoder(dev, ctx, p);
}

}  // namespace rc::host
