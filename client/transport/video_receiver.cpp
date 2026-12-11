#include "client/transport/video_receiver.h"

#include <cstring>

namespace rc::client {

VideoReceiver::VideoReceiver(NackFn nack, KeyReqFn keyreq, ReceiverConfig cfg)
    : nack_(std::move(nack)), keyreq_(std::move(keyreq)), cfg_(cfg) {}

void VideoReceiver::OnPacket(uint32_t seq, const wire::VideoFragHdr& fh, const uint8_t* payload, size_t len,
                             uint64_t now_us) {
  stats_.packets++;
  // ---- 包序号：记录缺口，供 NACK ----
  if (!started_) {
    started_ = true;
    highest_seq_ = seq;
    next_frame_ = fh.frame_id;
  } else if (static_cast<int32_t>(seq - highest_seq_) > 0) {
    uint32_t gap = seq - highest_seq_ - 1;
    if (gap > 2000) gap = 0;  // 序号跳得离谱（对端重启），不追
    for (uint32_t s = highest_seq_ + 1; s != seq && gap > 0; ++s, --gap) missing_[s] = Missing{now_us, 0, 0};
    highest_seq_ = seq;
  } else {
    missing_.erase(seq);  // 迟到或重传到达
  }

  // ---- 帧重组 ----
  if (static_cast<int32_t>(fh.frame_id - next_frame_) < 0) {  // 已交付或已丢弃的旧帧（多为迟到的重传）
    stats_.duplicates++;
    return;
  }
  if (fh.frag_cnt == 0 || fh.frag_idx >= fh.frag_cnt) return;
  Assembly& a = frames_[fh.frame_id];
  if (a.frag_cnt == 0) {
    a.frag_cnt = fh.frag_cnt;
    a.size = fh.frame_size;
    a.key = (fh.frame_flags & wire::kFrameFlagKey) != 0;
    a.capture_ts = fh.capture_ts_us;
    a.w = fh.width;
    a.h = fh.height;
    a.first_us = now_us;
    a.data.resize(fh.frame_size);
    a.have.assign(fh.frag_cnt, false);
  }
  if (a.have[fh.frag_idx]) {
    stats_.duplicates++;
    return;
  }
  size_t off = static_cast<size_t>(fh.frag_idx) * wire::kMaxFragPayload;
  if (off + len > a.data.size()) return;  // 畸形包
  std::memcpy(a.data.data() + off, payload, len);
  a.have[fh.frag_idx] = true;
  a.got++;
  Deliver(now_us);
}

void VideoReceiver::Deliver(uint64_t now_us) {
  for (;;) {
    auto it = frames_.find(next_frame_);
    if (it == frames_.end() || !it->second.Complete()) break;
    Assembly& a = it->second;
    if (waiting_key_ && !a.key) {
      // 等关键帧期间的 P 帧没法解，丢掉
      stats_.frames_dropped++;
      frames_.erase(it);
      next_frame_++;
      continue;
    }
    waiting_key_ = false;
    Frame f;
    f.id = it->first;
    f.data = std::move(a.data);
    f.key = a.key;
    f.capture_ts_us = a.capture_ts;
    f.width = a.w;
    f.height = a.h;
    f.first_packet_us = a.first_us;
    f.complete_us = now_us;
    ready_.push_back(std::move(f));
    stats_.frames_out++;
    frames_.erase(it);
    next_frame_++;
  }
  // 队头没完成但后面已有帧：开始计时
  bool later_exists = !frames_.empty() && static_cast<int32_t>(frames_.rbegin()->first - next_frame_) > 0;
  if (later_exists) {
    if (stall_since_us_ == 0) stall_since_us_ = now_us;
  } else {
    stall_since_us_ = 0;
  }
}

void VideoReceiver::RequestKey(uint64_t now_us) {
  if (now_us - last_keyreq_us_ < cfg_.keyreq_interval_us && last_keyreq_us_ != 0) return;
  last_keyreq_us_ = now_us;
  stats_.keyreqs++;
  if (keyreq_) keyreq_();
}

void VideoReceiver::Tick(uint64_t now_us) {
  // ---- NACK ----
  std::vector<uint32_t> want;
  for (auto it = missing_.begin(); it != missing_.end();) {
    Missing& m = it->second;
    if (m.tries >= cfg_.nack_max_tries) {
      stats_.lost++;
      it = missing_.erase(it);
      continue;
    }
    bool due = m.tries == 0 ? now_us - m.since_us >= cfg_.nack_delay_us
                            : now_us - m.last_nack_us >= cfg_.nack_interval_us;
    if (due && want.size() < wire::kMaxNackSeqs) {
      want.push_back(it->first);
      m.tries++;
      m.last_nack_us = now_us;
    }
    ++it;
  }
  if (!want.empty()) {
    stats_.nacks += static_cast<uint32_t>(want.size());
    if (nack_) nack_(want);
  }

  // ---- 队头超时：丢帧，跳到下一个已有的帧，等关键帧 ----
  if (stall_since_us_ != 0 && now_us - stall_since_us_ >= cfg_.frame_timeout_us) {
    // 优先跳到后面第一个完整的关键帧；没有就跳到最早的已有帧并进入等关键帧状态
    uint32_t target = 0;
    bool found_key = false;
    for (auto& [id, a] : frames_) {
      if (static_cast<int32_t>(id - next_frame_) <= 0) continue;
      if (a.Complete() && a.key) {
        target = id;
        found_key = true;
        break;
      }
    }
    if (!found_key) {
      for (auto& [id, a] : frames_) {
        if (static_cast<int32_t>(id - next_frame_) > 0) {
          target = id;
          break;
        }
      }
    }
    if (target != 0) {
      stats_.frames_dropped += target - next_frame_;
      for (auto it = frames_.begin(); it != frames_.end();) {
        if (static_cast<int32_t>(it->first - target) < 0)
          it = frames_.erase(it);
        else
          ++it;
      }
      next_frame_ = target;
      waiting_key_ = !found_key;
      if (waiting_key_) RequestKey(now_us);
    }
    stall_since_us_ = 0;
    Deliver(now_us);
  }
  if (waiting_key_ && started_) {
    // 已经有关键帧在路上（收到了它的部分分片）就先等它，不重复请求
    bool key_in_flight = false;
    for (auto& [id, a] : frames_) {
      if (a.key && static_cast<int32_t>(id - next_frame_) >= 0) {
        key_in_flight = true;
        break;
      }
    }
    if (!key_in_flight) RequestKey(now_us);
  }
}

bool VideoReceiver::PopFrame(Frame* out) {
  if (ready_.empty()) return false;
  *out = std::move(ready_.front());
  ready_.pop_front();
  return true;
}

VideoReceiver::Stats VideoReceiver::TakeStats() {
  Stats s = stats_;
  stats_ = {};
  return s;
}

}  // namespace rc::client
