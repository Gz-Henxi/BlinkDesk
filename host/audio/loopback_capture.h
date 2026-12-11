// 被控端系统声音采集：WASAPI 回环（loopback）采默认播放设备，
// 统一转成 48 kHz 双声道 16 位（多声道向下混成双声道，采样率不同就线性插值重采样）。
// 调用线程要先 CoInitializeEx。没有声音在放时系统不给数据，Read 就什么也不加。
#pragma once
#include <windows.h>

#include <cstdint>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <memory>
#include <string>
#include <vector>

namespace rc::host {

class LoopbackCapture {
 public:
  LoopbackCapture();
  ~LoopbackCapture();
  // 打开默认播放设备的回环。失败返回 false，原因写进 error()
  bool Start();
  // 取出现有的声音，追加到 out（交错双声道）。设备没了 / 默认设备换了返回 false，调用方重建
  bool Read(std::vector<int16_t>* out);
  const std::string& error() const { return error_; }
  const std::string& description() const { return desc_; }

 private:
  struct Impl;
  std::unique_ptr<Impl> p_;
  std::string error_, desc_;
};

// 被控电脑自己静音、控制端照样听。把默认播放设备静音——回环采集拿到的是静音之前的声音
// （本机实测：静音时回环照样拿到满幅度的测试音）。只恢复自己改过的：本来就静音的不动，关掉时改回原样。
// 默认播放设备换了：旧的改回原样，新的静音。调用线程要先 CoInitializeEx
class LocalMute {
 public:
  ~LocalMute() { Set(false); }
  void Set(bool on);   // 每轮调用，内部每 2 秒查一次默认设备有没有换
 private:
  void Restore();
  Microsoft::WRL::ComPtr<IMMDeviceEnumerator> en_;
  Microsoft::WRL::ComPtr<IAudioEndpointVolume> ev_;
  std::wstring dev_id_;
  bool active_ = false, prev_ = false;
  uint64_t next_check_ = 0;
};

}  // namespace rc::host
