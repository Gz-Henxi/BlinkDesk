// 视频发送：分片、限速（pacer）、保存发送历史以响应 NACK（FR-206 的 M1 部分）。
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "protocol/rc_wire.h"

namespace rc::host {

class VideoSender {
 public:
  using SendFn = std::function<void(const uint8_t* data, size_t len)>;

  explicit VideoSender(SendFn fn, size_t history_packets = 8192);

  // 编码线程调用。会按限速节奏阻塞，直到整帧送出。
  void SendFrame(const uint8_t* data, size_t size, bool key, uint64_t capture_ts_us, uint16_t w, uint16_t h);
  // 接收线程调用：重传历史里还在的包
  void OnNack(const uint32_t* seqs, size_t n);
  // 限速，bit/s；0 = 不限速
  void SetPacingRate(uint64_t bps);
  void SetEncoderKind(uint8_t k) { encoder_kind_ = k; }

  struct Stats {
    uint64_t packets = 0;
    uint64_t bytes = 0;
    uint64_t resent = 0;
    uint64_t nack_miss = 0;  // 请求重传但历史里已经没有
    uint32_t frames = 0;
  };
  Stats stats();

  // 测试用：丢包注入，按概率丢弃首发包（重传不丢），0..1
  void SetLossInjection(double ratio) { loss_ = ratio; }

 private:
  void Pace(size_t bytes);

  SendFn send_;
  std::mutex mu_;  // 保护 history_ 和 stats_
  struct Slot {
    uint32_t seq = 0;
    bool used = false;
    std::vector<uint8_t> pkt;
  };
  std::vector<Slot> history_;
  uint32_t next_seq_ = 1;
  uint32_t next_frame_ = 1;
  Stats stats_;

  uint64_t pace_bps_ = 200'000'000;
  double tokens_ = 0;
  uint64_t last_refill_us_ = 0;
  double loss_ = 0;
  uint8_t encoder_kind_ = 0;
  uint32_t rng_ = 0x12345678;
};

}  // namespace rc::host
