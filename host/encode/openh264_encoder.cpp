// OpenH264 软件编码兜底（FR-202）。屏幕内容模式，4 条带 4 线程。
#include <wrl/client.h>

#include "common/log.h"
#include "common/openh264_loader.h"
#include "host/encode/encoder.h"

namespace rc::host {

void BgraToI420(const uint8_t* bgra, int stride, int w, int h, uint8_t* y, uint8_t* u, uint8_t* v) {
  // BT.709 有限范围，定点 8 位系数（见 docs/ 附注）
  for (int row = 0; row < h; ++row) {
    const uint8_t* s = bgra + static_cast<size_t>(row) * stride;
    uint8_t* yd = y + static_cast<size_t>(row) * w;
    for (int x = 0; x < w; ++x) {
      int b = s[x * 4 + 0], g = s[x * 4 + 1], r = s[x * 4 + 2];
      yd[x] = static_cast<uint8_t>(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
    }
  }
  const int cw = w / 2, ch = h / 2;
  for (int row = 0; row < ch; ++row) {
    const uint8_t* s0 = bgra + static_cast<size_t>(row * 2) * stride;
    const uint8_t* s1 = s0 + stride;
    uint8_t* ud = u + static_cast<size_t>(row) * cw;
    uint8_t* vd = v + static_cast<size_t>(row) * cw;
    for (int x = 0; x < cw; ++x) {
      const uint8_t* a = s0 + x * 8;
      const uint8_t* c = s1 + x * 8;
      int b = (a[0] + a[4] + c[0] + c[4] + 2) >> 2;
      int g = (a[1] + a[5] + c[1] + c[5] + 2) >> 2;
      int r = (a[2] + a[6] + c[2] + c[6] + 2) >> 2;
      ud[x] = static_cast<uint8_t>(128 + ((-26 * r - 87 * g + 112 * b + 128) >> 8));
      vd[x] = static_cast<uint8_t>(128 + ((112 * r - 102 * g - 10 * b + 128) >> 8));
    }
  }
}

namespace {

using Microsoft::WRL::ComPtr;

class OpenH264Encoder : public Encoder {
 public:
  ~OpenH264Encoder() override {
    if (enc_) {
      enc_->Uninitialize();
      LoadOpenH264().DestroyEncoder(enc_);
    }
  }
  EncoderKind kind() const override { return EncoderKind::OpenH264; }

  bool Init(ID3D11Device* dev, ID3D11DeviceContext* ctx, const EncodeParams& p) {
    p_ = p;
    dev_ = dev;
    ctx_ = ctx;
    const auto& api = LoadOpenH264();
    if (!api.ok || api.CreateEncoder(&enc_) != 0 || !enc_) return false;

    SEncParamExt e{};
    enc_->GetDefaultParams(&e);
    e.iUsageType = SCREEN_CONTENT_REAL_TIME;
    e.iPicWidth = p.width;
    e.iPicHeight = p.height;
    e.iTargetBitrate = static_cast<int>(p.bitrate_kbps * 1000);
    e.iMaxBitrate = static_cast<int>(p.bitrate_kbps * 1000);
    e.iRCMode = RC_BITRATE_MODE;
    e.fMaxFrameRate = static_cast<float>(p.fps);
    e.iTemporalLayerNum = 1;
    e.iSpatialLayerNum = 1;
    e.uiIntraPeriod = 0;  // 只在请求时出 IDR
    e.eSpsPpsIdStrategy = CONSTANT_ID;
    e.bEnableFrameSkip = true;
    e.bEnableSceneChangeDetect = true;     // 屏幕内容模式下 OpenH264 要求开启
    e.bEnableBackgroundDetection = false;  // 屏幕内容模式不支持
    e.bEnableAdaptiveQuant = false;
    e.bEnableDenoise = false;
    e.iComplexityMode = LOW_COMPLEXITY;
    e.iMultipleThreadIdc = 4;
    auto& sl = e.sSpatialLayers[0];
    sl.iVideoWidth = p.width;
    sl.iVideoHeight = p.height;
    sl.fFrameRate = static_cast<float>(p.fps);
    sl.iSpatialBitrate = e.iTargetBitrate;
    sl.iMaxSpatialBitrate = e.iMaxBitrate;
    sl.sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
    sl.sSliceArgument.uiSliceNum = 4;
    if (enc_->InitializeExt(&e) != cmResultSuccess) {
      log::Error("OpenH264 InitializeExt 失败");
      return false;
    }
    int fmt = videoFormatI420;
    enc_->SetOption(ENCODER_OPTION_DATAFORMAT, &fmt);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = p.width;
    td.Height = p.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging_))) return false;
    i420_.resize(static_cast<size_t>(p.width) * p.height * 3 / 2);
    log::Info("编码器: OpenH264 屏幕内容模式 {}x{}@{} {}kbps", p.width, p.height, p.fps, p.bitrate_kbps);
    return true;
  }

  bool Encode(ID3D11Texture2D* bgra, bool force_idr, std::vector<uint8_t>* out, bool* is_key) override {
    out->clear();
    ctx_->CopyResource(staging_.Get(), bgra);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    const int w = p_.width, h = p_.height;
    uint8_t* y = i420_.data();
    uint8_t* u = y + static_cast<size_t>(w) * h;
    uint8_t* v = u + static_cast<size_t>(w / 2) * (h / 2);
    BgraToI420(static_cast<const uint8_t*>(m.pData), static_cast<int>(m.RowPitch), w, h, y, u, v);
    ctx_->Unmap(staging_.Get(), 0);

    SSourcePicture pic{};
    pic.iColorFormat = videoFormatI420;
    pic.iPicWidth = w;
    pic.iPicHeight = h;
    pic.iStride[0] = w;
    pic.iStride[1] = pic.iStride[2] = w / 2;
    pic.pData[0] = y;
    pic.pData[1] = u;
    pic.pData[2] = v;
    pic.uiTimeStamp = static_cast<long long>(frame_no_++ * 1000 / p_.fps);
    if (force_idr) enc_->ForceIntraFrame(true);
    SFrameBSInfo info{};
    if (enc_->EncodeFrame(&pic, &info) != cmResultSuccess) return false;
    if (info.eFrameType == videoFrameTypeSkip) return true;
    for (int l = 0; l < info.iLayerNum; ++l) {
      const SLayerBSInfo& L = info.sLayerInfo[l];
      int sz = 0;
      for (int n = 0; n < L.iNalCount; ++n) sz += L.pNalLengthInByte[n];
      out->insert(out->end(), L.pBsBuf, L.pBsBuf + sz);
    }
    *is_key = info.eFrameType == videoFrameTypeIDR || info.eFrameType == videoFrameTypeI;
    return true;
  }

  void SetBitrate(uint32_t kbps) override {
    if (kbps == p_.bitrate_kbps) return;
    p_.bitrate_kbps = kbps;
    SBitrateInfo bi{SPATIAL_LAYER_ALL, static_cast<int>(kbps * 1000)};
    enc_->SetOption(ENCODER_OPTION_MAX_BITRATE, &bi);
    enc_->SetOption(ENCODER_OPTION_BITRATE, &bi);
  }

 private:
  ISVCEncoder* enc_ = nullptr;
  ID3D11Device* dev_ = nullptr;
  ID3D11DeviceContext* ctx_ = nullptr;
  ComPtr<ID3D11Texture2D> staging_;
  std::vector<uint8_t> i420_;
  EncodeParams p_;
  uint64_t frame_no_ = 0;
};

}  // namespace

std::unique_ptr<Encoder> CreateOpenH264Encoder(ID3D11Device* dev, ID3D11DeviceContext* ctx, const EncodeParams& p) {
  auto e = std::make_unique<OpenH264Encoder>();
  if (!e->Init(dev, ctx, p)) return nullptr;
  return e;
}

}  // namespace rc::host
