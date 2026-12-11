// Media Foundation H.264 解码（01 漏写的控制端解码）。
// 硬解：DXVA + IMFDXGIDeviceManager，输出 D3D11 纹理；软解：输出系统内存 NV12。
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

#include <vector>

#include "client/decode/decoder.h"
#include "common/log.h"

namespace rc::client {

using Microsoft::WRL::ComPtr;

namespace {

bool EnsureMfStarted() {
  static bool ok = [] {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)hr;
    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) log::Error("MFStartup 失败 {}", log::Hr(hr));
    return SUCCEEDED(hr);
  }();
  return ok;
}

class MfDecoder : public Decoder {
 public:
  ~MfDecoder() override {
    if (mft_) mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
  }
  const char* Name() const override { return hw_ ? "MF-DXVA" : "MF-软解"; }

  bool Init(ID3D11Device* dev, bool hw) {
    if (!EnsureMfStarted()) return false;
    hw_ = hw;
    // 每个线程都要初始化 COM（解码在渲染线程上跑）
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_));
    if (FAILED(hr)) {
      log::Warn("创建 MF H.264 解码器失败 {}（Windows N 版需装媒体功能包）", log::Hr(hr));
      return false;
    }
    ComPtr<IMFAttributes> attrs;
    mft_->GetAttributes(&attrs);
    if (attrs) attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(mft_.As(&codec))) {
      VARIANT v{};
      v.vt = VT_UI4;
      v.ulVal = 1;
      codec->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }
    if (hw) {
      UINT32 aware = 0;
      if (!attrs || FAILED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware)) || !aware) {
        log::Info("MF 解码器不支持 D3D11，放弃硬解");
        return false;
      }
      UINT token = 0;
      hr = MFCreateDXGIDeviceManager(&token, &mgr_);
      if (SUCCEEDED(hr)) hr = mgr_->ResetDevice(dev, token);
      if (SUCCEEDED(hr)) hr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(mgr_.Get()));
      if (FAILED(hr)) {
        log::Info("MF 硬解不可用 {}（显卡不支持 DXVA H.264？）", log::Hr(hr));
        return false;
      }
    }
    ComPtr<IMFMediaType> in;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, 1920, 1080);  // 只是初始提示，码流变化会触发 STREAM_CHANGE
    hr = mft_->SetInputType(0, in.Get(), 0);
    if (FAILED(hr)) {
      log::Warn("MF SetInputType 失败 {}", log::Hr(hr));
      return false;
    }
    if (!PickOutputType()) return false;
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    log::Info("解码器: {}", Name());
    return true;
  }

  bool Decode(const uint8_t* data, size_t size, const std::function<void(const DecodedFrame&)>& on_frame) override {
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateSample(&sample)) || FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(size), &buf))) return false;
    BYTE* p = nullptr;
    buf->Lock(&p, nullptr, nullptr);
    memcpy(p, data, size);
    buf->Unlock();
    buf->SetCurrentLength(static_cast<DWORD>(size));
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(static_cast<LONGLONG>(frame_no_) * 166667);
    sample->SetSampleDuration(166667);
    frame_no_++;

    HRESULT hr = mft_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      if (!Drain(on_frame)) return false;
      hr = mft_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) {
      log::Warn("MF ProcessInput 失败 {}", log::Hr(hr));
      return false;
    }
    return Drain(on_frame);
  }

 private:
  bool PickOutputType() {
    for (DWORD i = 0;; ++i) {
      ComPtr<IMFMediaType> t;
      HRESULT hr = mft_->GetOutputAvailableType(0, i, &t);
      if (FAILED(hr)) break;
      GUID sub{};
      t->GetGUID(MF_MT_SUBTYPE, &sub);
      if (sub == MFVideoFormat_NV12) {
        hr = mft_->SetOutputType(0, t.Get(), 0);
        if (FAILED(hr)) return false;
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
        coded_w_ = static_cast<int>(w);
        coded_h_ = static_cast<int>(h);
        mft_->GetOutputStreamInfo(0, &osi_);
        return true;
      }
    }
    log::Warn("MF 解码器没有 NV12 输出");
    return false;
  }

  bool Drain(const std::function<void(const DecodedFrame&)>& on_frame) {
    for (;;) {
      MFT_OUTPUT_DATA_BUFFER odb{};
      ComPtr<IMFSample> own;
      bool provides = (osi_.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
      if (!provides) {
        ComPtr<IMFMediaBuffer> b;
        MFCreateSample(&own);
        MFCreateMemoryBuffer(osi_.cbSize, &b);
        own->AddBuffer(b.Get());
        odb.pSample = own.Get();
      }
      DWORD status = 0;
      HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
      if (odb.pEvents) odb.pEvents->Release();
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (!PickOutputType()) return false;
        log::Info("MF 解码输出尺寸 {}x{}", coded_w_, coded_h_);
        continue;
      }
      if (FAILED(hr)) {
        log::Warn("MF ProcessOutput 失败 {}", log::Hr(hr));
        return false;
      }
      ComPtr<IMFSample> out;
      out.Attach(odb.pSample);
      if (!provides) out.Get()->AddRef();  // own 也持有一份
      Deliver(out.Get(), on_frame);
    }
  }

  void Deliver(IMFSample* s, const std::function<void(const DecodedFrame&)>& on_frame) {
    ComPtr<IMFMediaBuffer> mb;
    if (FAILED(s->GetBufferByIndex(0, &mb))) return;
    DecodedFrame f;
    f.coded_width = coded_w_;
    f.coded_height = coded_h_;
    ComPtr<IMFDXGIBuffer> dx;
    if (hw_ && SUCCEEDED(mb.As(&dx))) {
      ComPtr<ID3D11Texture2D> tex;
      if (SUCCEEDED(dx->GetResource(IID_PPV_ARGS(&tex)))) {
        dx->GetSubresourceIndex(&f.subresource);
        f.gpu = true;
        f.texture = tex.Get();
        on_frame(f);
      }
      return;
    }
    ComPtr<IMF2DBuffer> b2;
    BYTE* base = nullptr;
    LONG pitch = 0;
    if (SUCCEEDED(mb.As(&b2)) && SUCCEEDED(b2->Lock2D(&base, &pitch))) {
      f.y = base;
      f.y_pitch = pitch;
      f.uv = base + static_cast<size_t>(pitch) * coded_h_;
      f.uv_pitch = pitch;
      on_frame(f);
      b2->Unlock2D();
      return;
    }
    BYTE* p = nullptr;
    DWORD len = 0;
    if (SUCCEEDED(mb->Lock(&p, nullptr, &len))) {
      f.y = p;
      f.y_pitch = coded_w_;
      f.uv = p + static_cast<size_t>(coded_w_) * coded_h_;
      f.uv_pitch = coded_w_;
      on_frame(f);
      mb->Unlock();
    }
  }

  ComPtr<IMFTransform> mft_;
  ComPtr<IMFDXGIDeviceManager> mgr_;
  MFT_OUTPUT_STREAM_INFO osi_{};
  bool hw_ = false;
  int coded_w_ = 0, coded_h_ = 0;
  uint64_t frame_no_ = 0;
};

}  // namespace

std::unique_ptr<Decoder> CreateMfDecoder(ID3D11Device* dev, bool hw) {
  auto d = std::make_unique<MfDecoder>();
  if (!d->Init(dev, hw)) return nullptr;
  return d;
}

std::unique_ptr<Decoder> CreateDecoder(const std::string& prefer, ID3D11Device* dev) {
  if (prefer == "auto" || prefer == "mf-hw")
    if (auto d = CreateMfDecoder(dev, true)) return d;
  if (prefer == "auto" || prefer == "mf-sw")
    if (auto d = CreateMfDecoder(dev, false)) return d;
  return CreateOpenH264Decoder();
}

}  // namespace rc::client
