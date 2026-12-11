#include "common/secure_channel.h"

#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>

#include <cstring>

#include "common/device_auth.h"
#include "protocol/rc_wire.h"

extern "C" {
#include "third_party/monocypher/monocypher.h"
}

namespace rc::sec {
namespace {

std::string Utf8(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

bool AllZero(const uint8_t* p, size_t n) {
  uint8_t d = 0;
  for (size_t i = 0; i < n; ++i) d |= p[i];
  return d == 0;
}

void Put32(std::vector<uint8_t>* v, uint32_t x) {
  for (int i = 0; i < 4; ++i) v->push_back(static_cast<uint8_t>(x >> (8 * i)));
}

void Append(std::vector<uint8_t>* v, const void* p, size_t n) {
  v->insert(v->end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
}

// 由会话主密钥派生子钥匙：BLAKE2b-256(key = isk, msg = label)
void Sub(const uint8_t isk[64], const char* label, Key32* out) {
  crypto_blake2b_keyed(out->data(), out->size(), isk, 64, reinterpret_cast<const uint8_t*>(label), std::strlen(label));
}

void NonceOf(uint64_t ctr, uint8_t nonce[24]) {
  std::memset(nonce, 0, 24);
  for (int i = 0; i < 8; ++i) nonce[i] = static_cast<uint8_t>(ctr >> (8 * i));
}

constexpr size_t kHdr = sizeof(wire::Header);
constexpr size_t kAd = kHdr + 8;  // 外层包头 + 计数器，参与校验

}  // namespace

void Random(void* p, size_t n) {
  BCryptGenRandom(nullptr, static_cast<PUCHAR>(p), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

Share::~Share() { crypto_wipe(scalar.data(), scalar.size()); }
SessionKeys::~SessionKeys() {
  crypto_wipe(c2h.data(), c2h.size());
  crypto_wipe(h2c.data(), h2c.size());
  crypto_wipe(confirm.data(), confirm.size());
}

bool MakeShare(uint32_t device_id, const std::wstring& password, const Sid& sid, Share* out) {
  // 生成元 G = Elligator2( BLAKE2b("rc-cpace-gen-v1" ‖ 设备码 ‖ 会话号 ‖ 密码长度 ‖ 密码) )
  std::vector<uint8_t> in;
  static const char kTag[] = "rc-cpace-gen-v1";
  Append(&in, kTag, sizeof(kTag));
  Put32(&in, device_id);
  Append(&in, sid.data(), sid.size());
  const std::string pw = Utf8(auth::NormalizePassword(password));  // 去空格、不分大小写，和界面显示一致
  Put32(&in, static_cast<uint32_t>(pw.size()));
  Append(&in, pw.data(), pw.size());
  uint8_t h[32], g[32];
  crypto_blake2b(h, sizeof(h), in.data(), in.size());
  crypto_wipe(in.data(), in.size());
  crypto_elligator_map(g, h);
  crypto_wipe(h, sizeof(h));
  Random(out->scalar.data(), out->scalar.size());
  crypto_x25519(out->point.data(), out->scalar.data(), g);  // X25519 会把标量乘 8，顺带清掉余因子
  crypto_wipe(g, sizeof(g));
  return !AllZero(out->point.data(), out->point.size());
}

bool DeriveSession(uint32_t device_id, const Sid& sid, const Share& mine, const Point& ya, const Point& yb,
                   const uint8_t* hello, size_t hello_len, SessionKeys* out) {
  if (AllZero(ya.data(), ya.size()) || AllZero(yb.data(), yb.size()) || ya == yb) return false;  // ya == yb：反射攻击
  const Point& theirs = (mine.point == ya) ? yb : ya;
  uint8_t k[32];
  crypto_x25519(k, mine.scalar.data(), theirs.data());
  if (AllZero(k, sizeof(k))) {  // 对方给了低阶点
    crypto_wipe(k, sizeof(k));
    return false;
  }
  // 会话主密钥 ISK = BLAKE2b-512(key = K, "rc-cpace-isk-v1" ‖ 设备码 ‖ 会话号 ‖ Ya ‖ Yb ‖ Hello)
  std::vector<uint8_t> t;
  static const char kTag[] = "rc-cpace-isk-v1";
  Append(&t, kTag, sizeof(kTag));
  Put32(&t, device_id);
  Append(&t, sid.data(), sid.size());
  Append(&t, ya.data(), ya.size());
  Append(&t, yb.data(), yb.size());
  Append(&t, hello, hello_len);
  uint8_t isk[64];
  crypto_blake2b_keyed(isk, sizeof(isk), k, sizeof(k), t.data(), t.size());
  crypto_wipe(k, sizeof(k));
  Sub(isk, "c2h", &out->c2h);
  Sub(isk, "h2c", &out->h2c);
  Sub(isk, "confirm", &out->confirm);
  crypto_wipe(isk, sizeof(isk));
  return true;
}

bool ConstantTimeEqual(const Key32& a, const Key32& b) { return crypto_verify32(a.data(), b.data()) == 0; }

Channel::Channel(const Key32& send_key, const Key32& recv_key) : send_(send_key), recv_(recv_key) {}

Channel::~Channel() {
  crypto_wipe(send_.data(), send_.size());
  crypto_wipe(recv_.data(), recv_.size());
}

void Channel::Seal(const uint8_t* plain, size_t n, std::vector<uint8_t>* out) {
  const uint64_t ctr = next_ctr_.fetch_add(1);
  out->resize(kAd + n + kMacSize);
  wire::Header h{wire::kMagic, wire::kVersion, wire::MsgType::Secure, 0, 0, 0};
  std::memcpy(out->data(), &h, kHdr);
  for (int i = 0; i < 8; ++i) (*out)[kHdr + i] = static_cast<uint8_t>(ctr >> (8 * i));
  uint8_t nonce[24];
  NonceOf(ctr, nonce);
  crypto_aead_lock(out->data() + kAd, out->data() + kAd + n, send_.data(), nonce, out->data(), kAd, plain, n);
  sealed_++;
}

bool Channel::Open(const uint8_t* pkt, size_t n, std::vector<uint8_t>* plain) {
  if (n < kAd + kMacSize + kHdr || !IsSecurePacket(pkt, n)) {
    bad_++;
    return false;
  }
  uint64_t ctr = 0;
  for (int i = 0; i < 8; ++i) ctr |= static_cast<uint64_t>(pkt[kHdr + i]) << (8 * i);
  if (!CheckReplay(ctr)) {
    replayed_++;
    return false;
  }
  const size_t len = n - kAd - kMacSize;
  plain->resize(len);
  uint8_t nonce[24];
  NonceOf(ctr, nonce);
  if (crypto_aead_unlock(plain->data(), pkt + kAd + len, recv_.data(), nonce, pkt, kAd, pkt + kAd, len) != 0) {
    bad_++;
    plain->clear();
    return false;
  }
  MarkSeen(ctr);  // 校验通过才记，伪造的包不能把窗口推走
  opened_++;
  return true;
}

bool Channel::CheckReplay(uint64_t ctr) {
  if (ctr == 0) return false;
  if (ctr > highest_) return true;
  if (highest_ - ctr >= kWindow) return false;  // 太旧
  return (seen_[(ctr % kWindow) / 64] >> (ctr % 64) & 1) == 0;
}

void Channel::MarkSeen(uint64_t ctr) {
  if (ctr > highest_) {
    // 往前滑：把中间跳过的位清零
    const uint64_t gap = ctr - highest_;
    if (gap >= kWindow) {
      seen_.fill(0);
    } else {
      for (uint64_t c = highest_ + 1; c < ctr; ++c) seen_[(c % kWindow) / 64] &= ~(1ull << (c % 64));
    }
    highest_ = ctr;
  }
  seen_[(ctr % kWindow) / 64] |= 1ull << (ctr % 64);
}

Channel::Stats Channel::stats() const { return {sealed_.load(), opened_.load(), bad_.load(), replayed_.load()}; }

bool IsSecurePacket(const uint8_t* pkt, size_t n) {
  if (!wire::ValidHeader(pkt, n)) return false;
  return reinterpret_cast<const wire::Header*>(pkt)->type == wire::MsgType::Secure;
}

bool IsPrivateAddress(uint32_t addr_be) {
  const uint32_t a = ntohl(addr_be);
  const auto in = [a](uint32_t net, int bits) { return (a >> (32 - bits)) == (net >> (32 - bits)); };
  return in(0x0A000000, 8)      // 10.0.0.0/8
         || in(0xAC100000, 12)  // 172.16.0.0/12
         || in(0xC0A80000, 16)  // 192.168.0.0/16
         || in(0x7F000000, 8)   // 127.0.0.0/8 本机
         || in(0xA9FE0000, 16)  // 169.254.0.0/16 链路本地
         || in(0x64400000, 10); // 100.64.0.0/10 Tailscale / 运营商级 NAT
}

}  // namespace rc::sec
