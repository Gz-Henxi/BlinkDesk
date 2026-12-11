// OpenH264 软解兜底：MF 不可用时（如 Windows N 版未装媒体功能包）使用。
#include <vector>

#include "client/decode/decoder.h"
#include "common/log.h"
#include "common/openh264_loader.h"

namespace rc::client {

namespace {

class OpenH264Decoder : public Decoder {
 public:
  ~OpenH264Decoder() override {
    if (dec_) {
      dec_->Uninitialize();
      LoadOpenH264().DestroyDecoder(dec_);
    }
  }
  const char* Name() const override { return "OpenH264"; }

  bool Init() {
    const auto& api = LoadOpenH264();
    if (!api.ok || api.CreateDecoder(&dec_) != 0 || !dec_) return false;
    SDecodingParam p{};
    p.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
    p.eEcActiveIdc = ERROR_CON_DISABLE;  // 丢帧由传输层请求关键帧处理，不做错误隐藏
    if (dec_->Initialize(&p) != 0) return false;
    log::Info("解码器: OpenH264");
    return true;
  }

  bool Decode(const uint8_t* data, size_t size, const std::function<void(const DecodedFrame&)>& on_frame) override {
    unsigned char* planes[3] = {};
    SBufferInfo info{};
    DECODING_STATE st = dec_->DecodeFrameNoDelay(data, static_cast<int>(size), planes, &info);
    if (st != dsErrorFree && st != dsRefLost && st != dsNoParamSets) {
      log::Warn("OpenH264 解码状态 {}", static_cast<int>(st));
    }
    if (info.iBufferStatus != 1) return true;
    const int w = info.UsrData.sSystemBuffer.iWidth;
    const int h = info.UsrData.sSystemBuffer.iHeight;
    const int ys = info.UsrData.sSystemBuffer.iStride[0];
    const int cs = info.UsrData.sSystemBuffer.iStride[1];
    // I420 → NV12：Y 直接引用，UV 交织到自己的缓冲
    uv_.resize(static_cast<size_t>(w) * (h / 2));
    for (int r = 0; r < h / 2; ++r) {
      const uint8_t* u = planes[1] + static_cast<size_t>(r) * cs;
      const uint8_t* v = planes[2] + static_cast<size_t>(r) * cs;
      uint8_t* d = uv_.data() + static_cast<size_t>(r) * w;
      for (int x = 0; x < w / 2; ++x) {
        d[x * 2] = u[x];
        d[x * 2 + 1] = v[x];
      }
    }
    DecodedFrame f;
    f.y = planes[0];
    f.y_pitch = ys;
    f.uv = uv_.data();
    f.uv_pitch = w;
    f.coded_width = w;
    f.coded_height = h;
    on_frame(f);
    return true;
  }

 private:
  ISVCDecoder* dec_ = nullptr;
  std::vector<uint8_t> uv_;
};

}  // namespace

std::unique_ptr<Decoder> CreateOpenH264Decoder() {
  auto d = std::make_unique<OpenH264Decoder>();
  if (!d->Init()) {
    log::Error("OpenH264 解码器初始化失败");
    return nullptr;
  }
  return d;
}

}  // namespace rc::client
