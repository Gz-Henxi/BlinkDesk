// 传输加密。
//
// 握手：CPace（平衡式 PAKE，X25519 + Elligator2，第三方库 Monocypher）。生成元由「设备码 + 连接密码 + 会话号」
// 映射到曲线上，双方各出一个随机标量，算出同一个共享密钥。抓包的人拿到的只有两个曲线点，没法拿去离线试密码；
// 冒充任何一方的人每次连接也只能试一个密码（被控端还有错 5 次锁 1 分钟）。
//
// 加密：每个 UDP 包整体用 XChaCha20-Poly1305 加密 + 校验，两个方向各用一把钥匙，nonce = 64 位递增计数器。
// 收方用 2048 包的滑动窗口拒绝重放。连上之后不再相信「来自那个地址」：解不开的包一律丢掉。
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rc::sec {

constexpr size_t kSidSize = 16;
constexpr size_t kPointSize = 32;
constexpr size_t kMacSize = 16;
// 加密包比明文多出来的字节：外层包头 20 + 计数器 8 + 校验 16
constexpr size_t kOverhead = 20 + 8 + kMacSize;

using Point = std::array<uint8_t, kPointSize>;
using Sid = std::array<uint8_t, kSidSize>;
using Key32 = std::array<uint8_t, 32>;

// 一方的临时握手材料：随机标量 + 自己的曲线点。析构时擦掉标量
struct Share {
  Key32 scalar{};
  Point point{};
  ~Share();
};

// 按「设备码 + 密码 + 会话号」生成本次的曲线点。失败（极小概率落到低阶点）返回 false，换个会话号重来即可
bool MakeShare(uint32_t device_id, const std::wstring& password, const Sid& sid, Share* out);

struct SessionKeys {
  Key32 c2h{};      // 控制端 → 被控端
  Key32 h2c{};      // 被控端 → 控制端
  Key32 confirm{};  // 控制端证明自己算对了（被控端比对）
  ~SessionKeys();
};

// 双方都调用：mine = 自己的 Share，ya = 控制端的点，yb = 被控端的点，hello = 控制端 HelloMsg 原始字节（防篡改）
bool DeriveSession(uint32_t device_id, const Sid& sid, const Share& mine, const Point& ya, const Point& yb,
                   const uint8_t* hello, size_t hello_len, SessionKeys* out);

bool ConstantTimeEqual(const Key32& a, const Key32& b);
void Random(void* p, size_t n);

// 一个方向一把钥匙的加密通道。Seal 线程安全（计数器原子递增）；Open 只能在一个线程里调用（重放窗口）
class Channel {
 public:
  Channel(const Key32& send_key, const Key32& recv_key);
  ~Channel();
  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;

  // 把一个完整明文包（带原来的 Header）封成加密包
  void Seal(const uint8_t* plain, size_t n, std::vector<uint8_t>* out);
  // 解开；校验失败、重放、太旧都返回 false
  bool Open(const uint8_t* pkt, size_t n, std::vector<uint8_t>* plain);

  struct Stats {
    uint64_t sealed = 0, opened = 0, bad = 0, replayed = 0;
  };
  Stats stats() const;

 private:
  bool CheckReplay(uint64_t ctr);  // 只查不记
  void MarkSeen(uint64_t ctr);

  Key32 send_{}, recv_{};
  std::atomic<uint64_t> next_ctr_{1};
  static constexpr uint64_t kWindow = 2048;
  uint64_t highest_ = 0;
  std::array<uint64_t, kWindow / 64> seen_{};
  std::atomic<uint64_t> sealed_{0}, opened_{0}, bad_{0}, replayed_{0};
};

// 是不是加密包（外层 Header.type == Secure）
bool IsSecurePacket(const uint8_t* pkt, size_t n);

// 来源地址是不是局域网 / 本机 / Tailscale（100.64.0.0/10）。addr 为网络字节序
bool IsPrivateAddress(uint32_t addr_be);

}  // namespace rc::sec
