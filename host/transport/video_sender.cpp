#include "host/transport/video_sender.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

#include "common/clock.h"
#include "common/udp_socket.h"

namespace rc::host {

namespace {
constexpr double kBurstBytes = 64 * 1024;  // 令牌桶容量：允许一次突发约 50 个包
}

VideoSender::VideoSender(SendFn fn, size_t history_packets) : send_(std::move(fn)), history_(history_packets) {}

void VideoSender::SetPacingRate(uint64_t bps) { pace_bps_ = bps; }

void VideoSender::Pace(size_t bytes) {
  if (pace_bps_ == 0) return;
  for (;;) {
    uint64_t now = NowUs();
    if (last_refill_us_ == 0) {
      last_refill_us_ = now;
      tokens_ = kBurstBytes;
    }
    tokens_ = std::min(kBurstBytes, tokens_ + (now - last_refill_us_) * (pace_bps_ / 8.0) / 1e6);
    last_refill_us_ = now;
    if (tokens_ >= static_cast<double>(bytes)) {
      tokens_ -= static_cast<double>(bytes);
      return;
    }
    double wait_us = (bytes - tokens_) * 8e6 / pace_bps_;
    if (wait_us > 1500)
      Sleep(1);  // 需要 timeBeginPeriod(1) 才精确，host_main 里已设置
    else
      SwitchToThread();
  }
}

void VideoSender::SendFrame(const uint8_t* data, size_t size, bool key, uint64_t capture_ts_us, uint16_t w,
                            uint16_t h) {
  const size_t frag_cnt = std::max<size_t>(1, (size + wire::kMaxFragPayload - 1) / wire::kMaxFragPayload);
  const uint32_t frame_id = next_frame_++;
  for (size_t i = 0; i < frag_cnt; ++i) {
    const size_t off = i * wire::kMaxFragPayload;
    const size_t len = std::min(wire::kMaxFragPayload, size - off);
    uint32_t seq;
    std::vector<uint8_t> pkt;
    {
      std::lock_guard lk(mu_);
      seq = next_seq_++;
    }
    PacketWriter pw(wire::MsgType::VideoFrag, seq, NowUs());
    wire::VideoFragHdr fh{};
    fh.frame_id = frame_id;
    fh.frag_idx = static_cast<uint16_t>(i);
    fh.frag_cnt = static_cast<uint16_t>(frag_cnt);
    fh.frame_size = static_cast<uint32_t>(size);
    fh.capture_ts_us = capture_ts_us;
    fh.frame_flags = key ? wire::kFrameFlagKey : 0;
    fh.codec = wire::Codec::H264;
    fh.encoder_kind = encoder_kind_;
    fh.width = w;
    fh.height = h;
    pw.Put(fh);
    pw.Append(data + off, len);

    Pace(pw.size());
    bool drop = false;
    if (loss_ > 0) {
      rng_ = rng_ * 1664525u + 1013904223u;
      drop = (rng_ >> 8) / static_cast<double>(1 << 24) < loss_;
    }
    if (!drop) send_(pw.data(), pw.size());

    std::lock_guard lk(mu_);
    Slot& s = history_[seq % history_.size()];
    s.seq = seq;
    s.used = true;
    s.pkt = std::move(pw.bytes());
    stats_.packets++;
    stats_.bytes += s.pkt.size();
  }
  std::lock_guard lk(mu_);
  stats_.frames++;
}

void VideoSender::OnNack(const uint32_t* seqs, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    std::vector<uint8_t> copy;
    {
      std::lock_guard lk(mu_);
      Slot& s = history_[seqs[i] % history_.size()];
      if (!s.used || s.seq != seqs[i]) {
        stats_.nack_miss++;
        continue;
      }
      copy = s.pkt;
      stats_.resent++;
    }
    send_(copy.data(), copy.size());  // 重传不走限速：它本来就晚了
  }
}

VideoSender::Stats VideoSender::stats() {
  std::lock_guard lk(mu_);
  return stats_;
}

}  // namespace rc::host
