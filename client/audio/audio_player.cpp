#include "client/audio/audio_player.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>

#include "common/clock.h"
#include "common/log.h"
#include "protocol/rc_wire.h"

namespace rc::client {

using Microsoft::WRL::ComPtr;

namespace {
constexpr size_t kPerMs = wire::kAudioRate / 1000 * wire::kAudioChannels;  // 每毫秒多少个 int16（双声道）
constexpr size_t kTarget = 40 * kPerMs;     // 攒够 40 ms 才开始放
constexpr size_t kHigh = 80 * kPerMs;       // 超过 80 ms：每 50 个样本跳一个，慢慢追上
                                            // （本机实测 30/50 ms 时每 10 秒断音 4～7 次，80 ms 时 0 次，宁可晚 20 ms）
constexpr size_t kTooMuch = 200 * kPerMs;   // 超过 200 ms：直接扔到 40 ms
constexpr size_t kCap = 500 * kPerMs;

std::wstring DefaultId(IMMDeviceEnumerator* en) {
  ComPtr<IMMDevice> d;
  if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d))) return L"";
  LPWSTR id = nullptr;
  std::wstring s;
  if (SUCCEEDED(d->GetId(&id)) && id) {
    s = id;
    CoTaskMemFree(id);
  }
  return s;
}
}  // namespace

AudioPlayer::AudioPlayer() = default;
AudioPlayer::~AudioPlayer() { Stop(); }

void AudioPlayer::Start() {
  if (th_.joinable()) return;
  quit_ = false;
  th_ = std::thread(&AudioPlayer::Loop, this);
}

void AudioPlayer::Stop() {
  quit_ = true;
  if (th_.joinable()) th_.join();
}

void AudioPlayer::SetVolume(int percent) { volume_ = std::clamp(percent, 0, 100); }

void AudioPlayer::SetMuted(bool m) {
  muted_ = m;
  if (m) {
    std::lock_guard lk(mu_);
    buf_.clear();
    prebuffering_ = true;
  }
}

void AudioPlayer::Push(const int16_t* pcm, int n, int lost_before) {
  std::lock_guard lk(mu_);
  ++pkts_;
  if (muted_) return;
  if (lost_before > 0 && lost_before <= 5) buf_.insert(buf_.end(), static_cast<size_t>(lost_before) * n * 2, 0);
  buf_.insert(buf_.end(), pcm, pcm + static_cast<size_t>(n) * 2);
  if (buf_.size() > kCap) buf_.erase(buf_.begin(), buf_.end() - kTarget);
}

AudioPlayer::Stats AudioPlayer::TakeStats() {
  std::lock_guard lk(mu_);
  Stats s;
  s.pkts = pkts_;
  s.underruns = underruns_;
  s.dropped_ms = static_cast<uint32_t>(dropped_samples_ / kPerMs);
  s.buffered_ms = static_cast<int>(buf_.size() / kPerMs);
  s.device_ok = device_ok_;
  pkts_ = underruns_ = dropped_samples_ = 0;
  return s;
}

void AudioPlayer::Loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ComPtr<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
    log::Warn("声音：创建设备枚举失败，没法播放");
    CoUninitialize();
    return;
  }
  HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  uint64_t last_fail_log = 0;
  while (!quit_) {
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    WAVEFORMATEX fmt{};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = wire::kAudioChannels;
    fmt.nSamplesPerSec = wire::kAudioRate;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = static_cast<WORD>(fmt.nChannels * 2);
    fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;
    UINT32 frames = 0;
    HRESULT hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
    if (SUCCEEDED(hr))
      hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                              AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                  AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                              200'000, 0, &fmt, nullptr);  // 20 ms
    if (SUCCEEDED(hr)) hr = client->SetEventHandle(ev);
    if (SUCCEEDED(hr)) hr = client->GetBufferSize(&frames);
    if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
    if (SUCCEEDED(hr)) hr = client->Start();
    if (FAILED(hr)) {
      device_ok_ = false;
      if (NowUs() - last_fail_log > 30'000'000) {
        log::Warn("声音：打不开本机播放设备（0x{:08X}），2 秒后再试", static_cast<uint32_t>(hr));
        last_fail_log = NowUs();
      }
      for (int i = 0; i < 20 && !quit_; ++i) Sleep(100);
      continue;
    }
    device_ok_ = true;
    const std::wstring id = DefaultId(en.Get());
    log::Info("声音：本机播放设备已打开（缓冲 {} 个样本）", frames);
    uint64_t last_check = NowUs();
    uint32_t skip_phase = 0;
    while (!quit_) {
      WaitForSingleObject(ev, 100);
      if (NowUs() - last_check > 1'000'000) {  // 换了默认设备（插耳机等）：重新打开
        last_check = NowUs();
        if (DefaultId(en.Get()) != id) {
          log::Info("声音：本机默认播放设备换了，重新打开");
          break;
        }
      }
      UINT32 pad = 0;
      if (FAILED(client->GetCurrentPadding(&pad))) break;
      const UINT32 avail = frames > pad ? frames - pad : 0;
      if (!avail) continue;
      BYTE* data = nullptr;
      if (FAILED(render->GetBuffer(avail, &data))) break;
      auto* out = reinterpret_cast<int16_t*>(data);
      const float v = volume_ / 100.0f;
      const float gain = muted_ ? 0.0f : v * v;  // 按人耳感觉：50% 听起来约一半响
      {
        std::lock_guard lk(mu_);
        if (buf_.size() > kTooMuch) {
          dropped_samples_ += static_cast<uint32_t>(buf_.size() - kTarget);
          buf_.erase(buf_.begin(), buf_.end() - kTarget);
        }
        if (prebuffering_ && buf_.size() >= kTarget) prebuffering_ = false;
        const bool catch_up = buf_.size() > kHigh;
        for (UINT32 i = 0; i < avail; ++i) {
          if (prebuffering_ || buf_.size() < 2) {
            if (!prebuffering_) {
              ++underruns_;
              prebuffering_ = true;
            }
            out[2 * i] = out[2 * i + 1] = 0;
            continue;
          }
          if (catch_up && ++skip_phase % 50 == 0 && buf_.size() >= 4) {
            buf_.pop_front();
            buf_.pop_front();
            dropped_samples_ += 2;
          }
          const float l = buf_.front() * gain;
          buf_.pop_front();
          const float r = buf_.front() * gain;
          buf_.pop_front();
          out[2 * i] = static_cast<int16_t>(std::clamp(std::lround(l), -32768L, 32767L));
          out[2 * i + 1] = static_cast<int16_t>(std::clamp(std::lround(r), -32768L, 32767L));
        }
      }
      if (FAILED(render->ReleaseBuffer(avail, 0))) break;
    }
    client->Stop();
    device_ok_ = false;
  }
  CloseHandle(ev);
  CoUninitialize();
}

}  // namespace rc::client
