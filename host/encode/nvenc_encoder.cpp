// NVENC 硬件编码（FR-202）。头文件来自 nv-codec-headers n12.0（NVENC API 12.0，驱动 ≥ 522.25）。
// 输入直接用 BGRA 纹理（NV_ENC_BUFFER_FORMAT_ARGB），颜色转换由 NVENC 内部完成，省掉一次着色器转换。
#include <windows.h>

#include <nvEncodeAPI.h>

#include <unordered_map>

#include "common/log.h"
#include "host/encode/encoder.h"

namespace rc::host {

namespace {

using PFN_CreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
using PFN_GetMaxVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);

class NvencEncoder : public Encoder {
 public:
  ~NvencEncoder() override { Shutdown(); }
  EncoderKind kind() const override { return EncoderKind::Nvenc; }

  bool Init(ID3D11Device* dev, const EncodeParams& p) {
    p_ = p;
    lib_ = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib_) {
      log::Info("NVENC 不可用：找不到 nvEncodeAPI64.dll（不是 NVIDIA 显卡或驱动未装）");
      return false;
    }
    auto get_max = reinterpret_cast<PFN_GetMaxVersion>(GetProcAddress(lib_, "NvEncodeAPIGetMaxSupportedVersion"));
    auto create = reinterpret_cast<PFN_CreateInstance>(GetProcAddress(lib_, "NvEncodeAPICreateInstance"));
    if (!get_max || !create) return false;
    uint32_t maxv = 0;
    get_max(&maxv);
    uint32_t need = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (maxv < need) {
      log::Warn("NVENC 驱动支持的 API 版本 {}.{} 低于需要的 {}.{}，请升级 NVIDIA 驱动（≥ 522.25）", maxv >> 4,
                maxv & 0xF, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
      return false;
    }
    fn_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (create(&fn_) != NV_ENC_SUCCESS) return false;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp{};
    sp.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sp.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    sp.device = dev;
    sp.apiVersion = NVENCAPI_VERSION;
    NVENCSTATUS st = fn_.nvEncOpenEncodeSessionEx(&sp, &enc_);
    if (st != NV_ENC_SUCCESS) {
      log::Warn("nvEncOpenEncodeSessionEx 失败 {}（采集所在适配器不是 NVIDIA？双显卡见 FR-203，M5 处理）",
                static_cast<int>(st));
      enc_ = nullptr;
      return false;
    }

    NV_ENC_PRESET_CONFIG pc{};
    pc.version = NV_ENC_PRESET_CONFIG_VER;
    pc.presetCfg.version = NV_ENC_CONFIG_VER;
    st = fn_.nvEncGetEncodePresetConfigEx(enc_, NV_ENC_CODEC_H264_GUID, NV_ENC_PRESET_P1_GUID,
                                          NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc);
    if (st != NV_ENC_SUCCESS) return Fail("nvEncGetEncodePresetConfigEx", st);
    cfg_ = pc.presetCfg;
    cfg_.gopLength = NVENC_INFINITE_GOPLENGTH;
    cfg_.frameIntervalP = 1;  // 不要 B 帧
    auto& h264 = cfg_.encodeCodecConfig.h264Config;
    h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
    h264.repeatSPSPPS = 1;
    // VUI：声明 BT.709 有限范围，与控制端着色器一致。TODO-VERIFY：确认 NVENC 内部 RGB→YUV 遵循该矩阵
    h264.h264VUIParameters.videoSignalTypePresentFlag = 1;
    h264.h264VUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    h264.h264VUIParameters.videoFullRangeFlag = 0;
    h264.h264VUIParameters.colourDescriptionPresentFlag = 1;
    h264.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    h264.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    h264.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    ApplyRate(p.bitrate_kbps);

    init_ = {};
    init_.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init_.encodeGUID = NV_ENC_CODEC_H264_GUID;
    init_.presetGUID = NV_ENC_PRESET_P1_GUID;
    init_.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    init_.encodeWidth = p.width;
    init_.encodeHeight = p.height;
    init_.darWidth = p.width;
    init_.darHeight = p.height;
    init_.maxEncodeWidth = p.width;
    init_.maxEncodeHeight = p.height;
    init_.frameRateNum = p.fps;
    init_.frameRateDen = 1;
    init_.enablePTD = 1;
    init_.encodeConfig = &cfg_;
    st = fn_.nvEncInitializeEncoder(enc_, &init_);
    if (st != NV_ENC_SUCCESS) return Fail("nvEncInitializeEncoder", st);

    NV_ENC_CREATE_BITSTREAM_BUFFER bb{};
    bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = fn_.nvEncCreateBitstreamBuffer(enc_, &bb);
    if (st != NV_ENC_SUCCESS) return Fail("nvEncCreateBitstreamBuffer", st);
    bitstream_ = bb.bitstreamBuffer;
    log::Info("编码器: NVENC H.264 P1/超低延迟 CBR {}x{}@{} {}kbps", p.width, p.height, p.fps, p.bitrate_kbps);
    return true;
  }

  bool Encode(ID3D11Texture2D* bgra, bool force_idr, std::vector<uint8_t>* out, bool* is_key) override {
    out->clear();
    NV_ENC_REGISTERED_PTR reg = Register(bgra);
    if (!reg) return false;
    NV_ENC_MAP_INPUT_RESOURCE mi{};
    mi.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mi.registeredResource = reg;
    NVENCSTATUS st = fn_.nvEncMapInputResource(enc_, &mi);
    if (st != NV_ENC_SUCCESS) return Fail("nvEncMapInputResource", st);

    NV_ENC_PIC_PARAMS pp{};
    pp.version = NV_ENC_PIC_PARAMS_VER;
    pp.inputBuffer = mi.mappedResource;
    pp.bufferFmt = mi.mappedBufferFmt;
    pp.inputWidth = p_.width;
    pp.inputHeight = p_.height;
    pp.outputBitstream = bitstream_;
    pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pp.inputTimeStamp = frame_no_++;
    if (force_idr) pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    st = fn_.nvEncEncodePicture(enc_, &pp);
    bool ok = false;
    if (st == NV_ENC_SUCCESS) {
      NV_ENC_LOCK_BITSTREAM lb{};
      lb.version = NV_ENC_LOCK_BITSTREAM_VER;
      lb.outputBitstream = bitstream_;
      if (fn_.nvEncLockBitstream(enc_, &lb) == NV_ENC_SUCCESS) {
        auto* b = static_cast<uint8_t*>(lb.bitstreamBufferPtr);
        out->assign(b, b + lb.bitstreamSizeInBytes);
        *is_key = lb.pictureType == NV_ENC_PIC_TYPE_IDR || lb.pictureType == NV_ENC_PIC_TYPE_I;
        fn_.nvEncUnlockBitstream(enc_, bitstream_);
        ok = true;
      }
    } else {
      log::Warn("nvEncEncodePicture 失败 {}", static_cast<int>(st));
    }
    fn_.nvEncUnmapInputResource(enc_, mi.mappedResource);
    return ok;
  }

  void SetBitrate(uint32_t kbps) override {
    if (!enc_ || kbps == p_.bitrate_kbps) return;
    p_.bitrate_kbps = kbps;
    ApplyRate(kbps);
    NV_ENC_RECONFIGURE_PARAMS rp{};
    rp.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    rp.reInitEncodeParams = init_;
    rp.reInitEncodeParams.encodeConfig = &cfg_;
    rp.resetEncoder = 0;
    rp.forceIDR = 0;
    NVENCSTATUS st = fn_.nvEncReconfigureEncoder(enc_, &rp);
    if (st != NV_ENC_SUCCESS) log::Warn("NVENC 改码率失败 {}", static_cast<int>(st));
  }

 private:
  void ApplyRate(uint32_t kbps) {
    auto& rc = cfg_.rcParams;
    rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    rc.averageBitRate = kbps * 1000;
    rc.maxBitRate = kbps * 1000;
    // VBV = 单帧：码率最平滑，延迟最低（代价是复杂画面 QP 上升）
    rc.vbvBufferSize = kbps * 1000 / static_cast<uint32_t>(p_.fps);
    rc.vbvInitialDelay = rc.vbvBufferSize;
  }

  NV_ENC_REGISTERED_PTR Register(ID3D11Texture2D* tex) {
    auto it = regs_.find(tex);
    if (it != regs_.end()) return it->second;
    NV_ENC_REGISTER_RESOURCE rr{};
    rr.version = NV_ENC_REGISTER_RESOURCE_VER;
    rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    rr.resourceToRegister = tex;
    rr.width = p_.width;
    rr.height = p_.height;
    rr.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;  // 内存顺序 B,G,R,A = DXGI_FORMAT_B8G8R8A8_UNORM
    rr.bufferUsage = NV_ENC_INPUT_IMAGE;
    NVENCSTATUS st = fn_.nvEncRegisterResource(enc_, &rr);
    if (st != NV_ENC_SUCCESS) {
      Fail("nvEncRegisterResource", st);
      return nullptr;
    }
    regs_[tex] = rr.registeredResource;
    return rr.registeredResource;
  }

  bool Fail(const char* what, NVENCSTATUS st) {
    const char* msg = (enc_ && fn_.nvEncGetLastErrorString) ? fn_.nvEncGetLastErrorString(enc_) : "";
    log::Error("{} 失败 {} {}", what, static_cast<int>(st), msg ? msg : "");
    return false;
  }

  void Shutdown() {
    if (enc_) {
      for (auto& [t, r] : regs_) fn_.nvEncUnregisterResource(enc_, r);
      regs_.clear();
      if (bitstream_) fn_.nvEncDestroyBitstreamBuffer(enc_, bitstream_);
      fn_.nvEncDestroyEncoder(enc_);
      enc_ = nullptr;
    }
    if (lib_) FreeLibrary(lib_);
    lib_ = nullptr;
  }

  HMODULE lib_ = nullptr;
  NV_ENCODE_API_FUNCTION_LIST fn_{};
  void* enc_ = nullptr;
  NV_ENC_CONFIG cfg_{};
  NV_ENC_INITIALIZE_PARAMS init_{};
  NV_ENC_OUTPUT_PTR bitstream_ = nullptr;
  std::unordered_map<ID3D11Texture2D*, NV_ENC_REGISTERED_PTR> regs_;
  EncodeParams p_;
  uint64_t frame_no_ = 0;
};

}  // namespace

std::unique_ptr<Encoder> CreateNvencEncoder(ID3D11Device* dev, const EncodeParams& p) {
  auto e = std::make_unique<NvencEncoder>();
  if (!e->Init(dev, p)) return nullptr;
  return e;
}

}  // namespace rc::host
