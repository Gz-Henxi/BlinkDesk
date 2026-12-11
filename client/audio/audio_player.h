// 控制端播放被控端的声音。
// 自己一个线程：WASAPI 共享模式打开默认播放设备（48 kHz 双声道 16 位，系统自动转换格式），
// 收到的声音先进缓冲，攒够约 40 ms 才开始放（网络抖动不断音）；缓冲多了就悄悄跳过一点、少了就补静音，
// 两台电脑的声卡时钟有一点点快慢差也不会越拖越晚。音量 / 静音只影响本机，不改对方电脑的音量。
#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rc::client {

class AudioPlayer {
 public:
  AudioPlayer();
  ~AudioPlayer();
  void Start();
  void Stop();
  // pcm：交错双声道，n = 每声道样本数；lost_before = 这包前面丢了几包（补同样长度的静音）
  void Push(const int16_t* pcm, int n, int lost_before);
  void SetVolume(int percent);  // 0～100
  void SetMuted(bool m);
  // 诊断：本秒收到的包数、欠载（没声音可放）次数、当前缓冲毫秒
  struct Stats {
    uint32_t pkts = 0, underruns = 0, dropped_ms = 0;
    int buffered_ms = 0;
    bool device_ok = false;
  };
  Stats TakeStats();

 private:
  void Loop();
  std::thread th_;
  std::atomic<bool> quit_{false};
  std::atomic<int> volume_{100};
  std::atomic<bool> muted_{false};
  std::mutex mu_;
  std::deque<int16_t> buf_;  // 交错双声道
  bool prebuffering_ = true;
  uint32_t pkts_ = 0, underruns_ = 0, dropped_samples_ = 0;
  std::atomic<bool> device_ok_{false};
};

}  // namespace rc::client
