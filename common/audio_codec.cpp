#include "common/audio_codec.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace rc::audio {

namespace {

constexpr int kMaxN = 4096;
constexpr uint32_t kEscapeQ = 24;   // 商 ≥ 24：写 24 个 1，再直接写 kEscapeBits 位的值
constexpr int kEscapeBits = 26;

class BitWriter {
 public:
  explicit BitWriter(std::vector<uint8_t>* out) : out_(out) {}
  void Put(uint32_t v, int bits) {  // 高位在前
    for (int i = bits - 1; i >= 0; --i) PutBit((v >> i) & 1);
  }
  void PutBit(uint32_t b) {
    cur_ = static_cast<uint8_t>((cur_ << 1) | (b & 1));
    if (++nbits_ == 8) {
      out_->push_back(cur_);
      cur_ = 0;
      nbits_ = 0;
    }
  }
  void Flush() {
    if (nbits_) out_->push_back(static_cast<uint8_t>(cur_ << (8 - nbits_)));
    cur_ = 0;
    nbits_ = 0;
  }

 private:
  std::vector<uint8_t>* out_;
  uint8_t cur_ = 0;
  int nbits_ = 0;
};

class BitReader {
 public:
  BitReader(const uint8_t* d, size_t n) : d_(d), n_(n) {}
  bool Bit(uint32_t* b) {
    if (pos_ >= n_ * 8) return false;
    *b = (d_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1;
    ++pos_;
    return true;
  }
  bool Get(int bits, uint32_t* v) {
    uint32_t r = 0;
    for (int i = 0; i < bits; ++i) {
      uint32_t b;
      if (!Bit(&b)) return false;
      r = (r << 1) | b;
    }
    *v = r;
    return true;
  }

 private:
  const uint8_t* d_;
  size_t n_;
  size_t pos_ = 0;
};

uint32_t ZigZag(int32_t r) { return (static_cast<uint32_t>(r) << 1) ^ static_cast<uint32_t>(r >> 31); }
int32_t UnZigZag(uint32_t u) { return static_cast<int32_t>(u >> 1) ^ -static_cast<int32_t>(u & 1); }

int32_t Predict(const int32_t* x, int i, int order) {
  const int o = std::min(order, i);
  if (o == 0) return 0;
  if (o == 1) return x[i - 1];
  return 2 * x[i - 1] - x[i - 2];
}

struct Choice {
  int order = 0;
  int k = 0;
};

Choice Choose(const int32_t* x, int n) {
  Choice best;
  uint64_t best_sum = UINT64_MAX;
  for (int order = 0; order <= 2; ++order) {
    uint64_t sum = 0;
    for (int i = 0; i < n; ++i) sum += ZigZag(x[i] - Predict(x, i, order));
    if (sum < best_sum) {
      best_sum = sum;
      best.order = order;
    }
  }
  // Rice 参数：大约 log2(平均值)
  int k = 0;
  while (k < 20 && (static_cast<uint64_t>(n) << (k + 1)) < best_sum) ++k;
  best.k = k;
  return best;
}

void PutChannel(BitWriter* bw, const int32_t* x, int n, const Choice& c) {
  for (int i = 0; i < n; ++i) {
    const uint32_t u = ZigZag(x[i] - Predict(x, i, c.order));
    const uint32_t q = u >> c.k;
    if (q >= kEscapeQ) {
      for (uint32_t j = 0; j < kEscapeQ; ++j) bw->PutBit(1);
      bw->Put(u, kEscapeBits);
    } else {
      for (uint32_t j = 0; j < q; ++j) bw->PutBit(1);
      bw->PutBit(0);
      if (c.k) bw->Put(u & ((1u << c.k) - 1), c.k);
    }
  }
}

bool GetChannel(BitReader* br, int32_t* x, int n, const Choice& c) {
  for (int i = 0; i < n; ++i) {
    uint32_t q = 0, b = 0;
    for (;;) {
      if (!br->Bit(&b)) return false;
      if (!b) break;
      if (++q == kEscapeQ) break;
    }
    uint32_t u = 0;
    if (q == kEscapeQ) {
      if (!br->Get(kEscapeBits, &u)) return false;
    } else {
      uint32_t low = 0;
      if (c.k && !br->Get(c.k, &low)) return false;
      u = (q << c.k) | low;
    }
    x[i] = UnZigZag(u) + Predict(x, i, c.order);
  }
  return true;
}

}  // namespace

wire::AudioCodec Encode(const int16_t* pcm, int n, std::vector<uint8_t>* out) {
  out->clear();
  n = std::clamp(n, 0, kMaxN);
  const size_t raw = static_cast<size_t>(n) * 4;
  int32_t mid[kMaxN], side[kMaxN];
  for (int i = 0; i < n; ++i) {
    const int32_t l = pcm[2 * i], r = pcm[2 * i + 1];
    mid[i] = (l + r) >> 1;
    side[i] = l - r;
  }
  const Choice cm = Choose(mid, n), cs = Choose(side, n);
  out->reserve(raw);
  out->push_back(static_cast<uint8_t>(cm.order | (cs.order << 2)));
  out->push_back(static_cast<uint8_t>(cm.k));
  out->push_back(static_cast<uint8_t>(cs.k));
  BitWriter bw(out);
  PutChannel(&bw, mid, n, cm);
  PutChannel(&bw, side, n, cs);
  bw.Flush();
  if (out->size() < raw) return wire::AudioCodec::Lossless;
  out->assign(reinterpret_cast<const uint8_t*>(pcm), reinterpret_cast<const uint8_t*>(pcm) + raw);
  return wire::AudioCodec::Pcm16;
}

bool Decode(wire::AudioCodec codec, const uint8_t* data, size_t len, int n, std::vector<int16_t>* pcm) {
  if (n <= 0 || n > kMaxN) return false;
  pcm->resize(static_cast<size_t>(n) * 2);
  if (codec == wire::AudioCodec::Pcm16) {
    if (len < static_cast<size_t>(n) * 4) return false;
    std::memcpy(pcm->data(), data, static_cast<size_t>(n) * 4);
    return true;
  }
  if (codec != wire::AudioCodec::Lossless || len < 3) return false;
  Choice cm, cs;
  cm.order = data[0] & 3;
  cs.order = (data[0] >> 2) & 3;
  cm.k = data[1];
  cs.k = data[2];
  if (cm.order > 2 || cs.order > 2 || cm.k > 20 || cs.k > 20) return false;
  int32_t mid[kMaxN], side[kMaxN];
  BitReader br(data + 3, len - 3);
  if (!GetChannel(&br, mid, n, cm) || !GetChannel(&br, side, n, cs)) return false;
  for (int i = 0; i < n; ++i) {
    // 还原：mid 丢掉的最低位就是 side 的奇偶
    const int32_t m = (mid[i] * 2) | (side[i] & 1);
    const int32_t l = (m + side[i]) >> 1, r = (m - side[i]) >> 1;
    (*pcm)[2 * i] = static_cast<int16_t>(std::clamp(l, -32768, 32767));
    (*pcm)[2 * i + 1] = static_cast<int16_t>(std::clamp(r, -32768, 32767));
  }
  return true;
}

}  // namespace rc::audio
