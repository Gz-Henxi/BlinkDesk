#include "host/audio/loopback_capture.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <format>

#include "common/clock.h"
#include "common/log.h"
#include "protocol/rc_wire.h"

namespace rc::host {

using Microsoft::WRL::ComPtr;

namespace {
std::string Hr(HRESULT hr) { return std::format("0x{:08X}", static_cast<uint32_t>(hr)); }

std::wstring DefaultRenderId(IMMDeviceEnumerator* en) {
  ComPtr<IMMDevice> dev;
  if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) return L"";
  LPWSTR id = nullptr;
  std::wstring s;
  if (SUCCEEDED(dev->GetId(&id)) && id) {
    s = id;
    CoTaskMemFree(id);
  }
  return s;
}
}  // namespace

struct LoopbackCapture::Impl {
  ComPtr<IMMDeviceEnumerator> en;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioCaptureClient> cap;
  std::wstring dev_id;
  uint32_t rate = 48000;
  int channels = 2;
  int bits = 32;
  bool is_float = true;
  int block = 8;
  // 重采样状态：pos = 下一个输出样本在输入序列里的位置（相对 prev 那个样本）
  double pos = 0;
  float prev_l = 0, prev_r = 0;
  bool have_prev = false;
  uint64_t last_dev_check_us = 0;
  std::vector<float> tmp;  // 混成双声道后的输入（交错）

  float Sample(const BYTE* p, int ch) const {
    const BYTE* s = p + ch * (bits / 8);
    if (is_float) return *reinterpret_cast<const float*>(s);
    switch (bits) {
      case 16: return *reinterpret_cast<const int16_t*>(s) / 32768.0f;
      case 24: {
        const int32_t v = (static_cast<int32_t>(s[0]) << 8) | (static_cast<int32_t>(s[1]) << 16) | (static_cast<int32_t>(s[2]) << 24);
        return static_cast<float>(v) / 2147483648.0f;
      }
      case 32: return static_cast<float>(*reinterpret_cast<const int32_t*>(s)) / 2147483648.0f;
      default: return 0;
    }
  }
};

LoopbackCapture::LoopbackCapture() : p_(std::make_unique<Impl>()) {}
LoopbackCapture::~LoopbackCapture() {
  if (p_ && p_->client) p_->client->Stop();
}

bool LoopbackCapture::Start() {
  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&p_->en));
  if (FAILED(hr)) {
    error_ = "创建设备枚举失败 " + Hr(hr);
    return false;
  }
  ComPtr<IMMDevice> dev;
  hr = p_->en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
  if (FAILED(hr)) {
    error_ = "没有默认播放设备 " + Hr(hr);
    return false;
  }
  p_->dev_id = DefaultRenderId(p_->en.Get());
  hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(p_->client.GetAddressOf()));
  if (FAILED(hr)) {
    error_ = "打开播放设备失败 " + Hr(hr);
    return false;
  }
  WAVEFORMATEX* mix = nullptr;
  hr = p_->client->GetMixFormat(&mix);
  if (FAILED(hr) || !mix) {
    error_ = "取不到声音格式 " + Hr(hr);
    return false;
  }
  p_->rate = mix->nSamplesPerSec;
  p_->channels = mix->nChannels;
  p_->bits = mix->wBitsPerSample;
  p_->block = mix->nBlockAlign;
  WORD tag = mix->wFormatTag;
  if (tag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix);
    tag = static_cast<WORD>(ext->SubFormat.Data1);  // KSDATAFORMAT_SUBTYPE_* 的 Data1 就是格式号
    if (ext->Samples.wValidBitsPerSample) {
      // 容器位数仍按 wBitsPerSample 取，有效位数只影响精度
    }
  }
  p_->is_float = tag == WAVE_FORMAT_IEEE_FLOAT;
  const bool ok_fmt = p_->channels >= 1 && p_->rate >= 8000 &&
                      (p_->is_float ? p_->bits == 32 : (tag == WAVE_FORMAT_PCM && (p_->bits == 16 || p_->bits == 24 || p_->bits == 32)));
  if (!ok_fmt) {
    error_ = std::format("不支持的声音格式（格式 {}，{} 位）", tag, p_->bits);
    CoTaskMemFree(mix);
    return false;
  }
  hr = p_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2'000'000, 0, mix, nullptr);  // 缓冲 200 ms
  CoTaskMemFree(mix);
  if (FAILED(hr)) {
    error_ = "回环初始化失败 " + Hr(hr);
    return false;
  }
  hr = p_->client->GetService(IID_PPV_ARGS(&p_->cap));
  if (FAILED(hr)) {
    error_ = "取不到采集接口 " + Hr(hr);
    return false;
  }
  hr = p_->client->Start();
  if (FAILED(hr)) {
    error_ = "开始采集失败 " + Hr(hr);
    return false;
  }
  desc_ = std::format("{} Hz {} 声道 {} 位{}", p_->rate, p_->channels, p_->bits, p_->is_float ? "浮点" : "整数");
  p_->last_dev_check_us = NowUs();
  return true;
}

bool LoopbackCapture::Read(std::vector<int16_t>* out) {
  Impl& s = *p_;
  if (!s.cap) return false;
  // 默认播放设备换了（插耳机、换音箱）：要重新打开，不然采的是旧设备、一直没声
  if (NowUs() - s.last_dev_check_us > 1'000'000) {
    s.last_dev_check_us = NowUs();
    if (DefaultRenderId(s.en.Get()) != s.dev_id) {
      error_ = "默认播放设备换了";
      return false;
    }
  }
  for (;;) {
    UINT32 next = 0;
    HRESULT hr = s.cap->GetNextPacketSize(&next);
    if (FAILED(hr)) {
      error_ = "采集出错 " + Hr(hr);
      return false;
    }
    if (next == 0) break;
    BYTE* data = nullptr;
    UINT32 frames = 0;
    DWORD flags = 0;
    hr = s.cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
    if (FAILED(hr)) {
      error_ = "取声音数据出错 " + Hr(hr);
      return false;
    }
    // 先混成双声道（浮点）。5.1 / 7.1：前左右 + 0.7×中置 + 0.7×后 / 侧，低音声道不要
    s.tmp.resize(static_cast<size_t>(frames) * 2);
    const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
    for (UINT32 i = 0; i < frames; ++i) {
      float l = 0, r = 0;
      if (!silent) {
        const BYTE* f = data + static_cast<size_t>(i) * s.block;
        l = s.Sample(f, 0);
        r = s.channels >= 2 ? s.Sample(f, 1) : l;
        if (s.channels >= 3) {
          const float c = s.Sample(f, 2) * 0.7071f;
          l += c;
          r += c;
        }
        if (s.channels >= 6) {
          l += s.Sample(f, 4) * 0.7071f;
          r += s.Sample(f, 5) * 0.7071f;
        }
        if (s.channels >= 8) {
          l += s.Sample(f, 6) * 0.7071f;
          r += s.Sample(f, 7) * 0.7071f;
        }
      }
      s.tmp[2 * i] = l;
      s.tmp[2 * i + 1] = r;
    }
    s.cap->ReleaseBuffer(frames);
    // 采样率换成 48 kHz：一样就直接转，不一样就线性插值
    auto put = [&](float l, float r) {
      out->push_back(static_cast<int16_t>(std::clamp(std::lround(l * 32767.0f), -32768L, 32767L)));
      out->push_back(static_cast<int16_t>(std::clamp(std::lround(r * 32767.0f), -32768L, 32767L)));
    };
    if (s.rate == wire::kAudioRate) {
      for (UINT32 i = 0; i < frames; ++i) put(s.tmp[2 * i], s.tmp[2 * i + 1]);
      continue;
    }
    const double step = static_cast<double>(s.rate) / wire::kAudioRate;  // 每个输出样本前进多少个输入样本
    for (UINT32 i = 0; i < frames; ++i) {
      const float cl = s.tmp[2 * i], cr = s.tmp[2 * i + 1];
      if (!s.have_prev) {
        s.prev_l = cl;
        s.prev_r = cr;
        s.have_prev = true;
        s.pos = 0;
        continue;
      }
      // 输出落在 prev（位置 0）和 cur（位置 1）之间的样本
      while (s.pos < 1.0) {
        const float t = static_cast<float>(s.pos);
        put(s.prev_l + (cl - s.prev_l) * t, s.prev_r + (cr - s.prev_r) * t);
        s.pos += step;
      }
      s.pos -= 1.0;
      s.prev_l = cl;
      s.prev_r = cr;
    }
  }
  return true;
}

}  // namespace rc::host

namespace rc::host {

void LocalMute::Restore() {
  if (active_ && ev_) {
    BOOL cur = FALSE;
    ev_->GetMute(&cur);
    if (cur && !prev_) ev_->SetMute(FALSE, nullptr);  // 本来没静音：改回去（中途有人自己调过就不管了）
    log::Info("声音：被控电脑的静音改回原样");
  }
  ev_.Reset();
  dev_id_.clear();
  active_ = false;
}

void LocalMute::Set(bool on) {
  if (!on) {
    if (active_) Restore();
    return;
  }
  const uint64_t now = NowUs();
  if (active_ && now < next_check_) return;
  next_check_ = now + 2'000'000;
  if (!en_ && FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en_)))) return;
  const std::wstring id = DefaultRenderId(en_.Get());
  if (active_ && id == dev_id_) return;
  if (active_) Restore();  // 默认播放设备换了
  if (id.empty()) return;
  ComPtr<IMMDevice> dev;
  if (FAILED(en_->GetDevice(id.c_str(), &dev)) ||
      FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ev_.ReleaseAndGetAddressOf())))) {
    log::Warn("声音：被控电脑静音失败（拿不到音量控制）");
    ev_.Reset();
    return;
  }
  BOOL was = FALSE;
  ev_->GetMute(&was);
  prev_ = was != FALSE;
  const HRESULT hr = ev_->SetMute(TRUE, nullptr);
  dev_id_ = id;
  active_ = true;
  if (FAILED(hr))
    log::Warn("声音：被控电脑静音失败 {}", Hr(hr));
  else
    log::Info("声音：被控电脑已静音（控制端照样听）{}", prev_ ? "，本来就是静音" : "");
}

}  // namespace rc::host
