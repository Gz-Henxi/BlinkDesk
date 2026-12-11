// 视频接收：重组分片、按序交付整帧、丢包 NACK、无法恢复时请求关键帧。
// 不碰网络和线程：由调用方喂包和驱动 Tick，方便单元测试。
#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <vector>

#include "protocol/rc_wire.h"

namespace rc::client {

struct ReceiverConfig {
  uint64_t nack_delay_us = 3'000;     // 发现缺口后等一会儿再 NACK，容忍乱序
  uint64_t nack_interval_us = 20'000; // 同一个包的 NACK 重发间隔
  int nack_max_tries = 5;             // 超过就放弃这个包
  uint64_t frame_timeout_us = 120'000;// 队头帧卡住超过这个时间就丢弃并请求关键帧
  uint64_t keyreq_interval_us = 300'000;
};

class VideoReceiver {
 public:
  struct Frame {
    uint32_t id = 0;
    std::vector<uint8_t> data;
    bool key = false;
    uint64_t capture_ts_us = 0;  // 被控端时钟，只用于计算帧间隔
    uint16_t width = 0, height = 0;
    uint64_t first_packet_us = 0;  // 本地时钟
    uint64_t complete_us = 0;
  };
  using NackFn = std::function<void(const std::vector<uint32_t>&)>;
  using KeyReqFn = std::function<void()>;

  VideoReceiver(NackFn nack, KeyReqFn keyreq, ReceiverConfig cfg = {});

  void OnPacket(uint32_t seq, const wire::VideoFragHdr& fh, const uint8_t* payload, size_t len, uint64_t now_us);
  void Tick(uint64_t now_us);
  bool PopFrame(Frame* out);
  // 按实测 RTT 调整：延迟高时多给重传留时间，不急着丢帧要关键帧（实机：RTT 抖到 200 ms+ 时
  // 120 ms 超时导致关键帧请求成串，关键帧又加重拥塞）
  void SetRtt(double rtt_ms) {
    const uint64_t rtt_us = static_cast<uint64_t>(rtt_ms * 1000);
    cfg_.frame_timeout_us = std::clamp<uint64_t>(rtt_us * 3 + 80'000, 120'000, 600'000);
    cfg_.nack_interval_us = std::clamp<uint64_t>(rtt_us + 10'000, 20'000, 200'000);
  }

  struct Stats {
    uint32_t packets = 0;
    uint32_t duplicates = 0;
    uint32_t lost = 0;          // NACK 放弃的包
    uint32_t nacks = 0;         // 发出的 NACK 条目数
    uint32_t frames_out = 0;
    uint32_t frames_dropped = 0;
    uint32_t keyreqs = 0;
  };
  Stats TakeStats();  // 取走并清零（窗口统计）

 private:
  struct Assembly {
    uint16_t frag_cnt = 0;
    uint16_t got = 0;
    uint32_t size = 0;
    bool key = false;
    uint64_t capture_ts = 0;
    uint16_t w = 0, h = 0;
    uint64_t first_us = 0;
    std::vector<uint8_t> data;
    std::vector<bool> have;
    bool Complete() const { return frag_cnt > 0 && got == frag_cnt; }
  };
  struct Missing {
    uint64_t since_us = 0;
    uint64_t last_nack_us = 0;
    int tries = 0;
  };

  void Deliver(uint64_t now_us);
  void RequestKey(uint64_t now_us);

  NackFn nack_;
  KeyReqFn keyreq_;
  ReceiverConfig cfg_;
  bool started_ = false;
  uint32_t highest_seq_ = 0;
  std::map<uint32_t, Missing> missing_;
  std::map<uint32_t, Assembly> frames_;
  uint32_t next_frame_ = 0;
  bool waiting_key_ = true;  // 刚开始或丢帧后，只接受关键帧
  uint64_t stall_since_us_ = 0;
  uint64_t last_keyreq_us_ = 0;
  std::deque<Frame> ready_;
  Stats stats_;
};

}  // namespace rc::client
