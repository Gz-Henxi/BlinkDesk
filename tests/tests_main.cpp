// 单元测试：发送端分片/NACK 与接收端重组/丢包恢复。无第三方框架，失败时返回非 0。
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <atomic>
#include <mutex>
#include <thread>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <random>
#include <vector>

#include "client/transport/video_receiver.h"
#include "common/audio_codec.h"
#include "common/clipboard_sync.h"
#include "common/clock.h"
#include "common/device_auth.h"
#include "common/file_clipboard.h"  // 带进 ole2.h：它把 small 定义成 char，下面测试里有叫 small 的变量
#include "common/net_scope.h"
#undef small
#include "common/file_transfer.h"
#include "common/input_seq.h"
#include "host/drop_folder.h"
#include "third_party/monocypher/monocypher.h"
#include "common/secure_channel.h"
#include "host/transport/video_sender.h"

using namespace rc;

static int g_fail = 0;
#define CHECK(c)                                                       \
  do {                                                                 \
    if (!(c)) {                                                        \
      std::printf("  失败: %s (%s:%d)\n", #c, __FILE__, __LINE__);     \
      g_fail++;                                                        \
    }                                                                  \
  } while (0)

// 把发送端输出的包解析后喂给接收端；可按规则丢包
struct Link {
  client::VideoReceiver* rx = nullptr;
  std::function<bool(uint32_t seq, bool resend)> drop;  // 返回 true 丢弃
  std::deque<std::vector<uint8_t>> pending;  // 模拟在途
  uint64_t now = 1'000'000;
  std::vector<uint32_t> resent_seen;

  void Deliver() {
    while (!pending.empty()) {
      auto p = std::move(pending.front());
      pending.pop_front();
      auto* h = reinterpret_cast<wire::Header*>(p.data());
      wire::VideoFragHdr fh;
      std::memcpy(&fh, p.data() + sizeof(wire::Header), sizeof(fh));
      size_t off = sizeof(wire::Header) + sizeof(fh);
      rx->OnPacket(h->seq, fh, p.data() + off, p.size() - off, now);
    }
  }
};

static std::vector<uint8_t> MakeFrame(size_t n, uint8_t seed) {
  std::vector<uint8_t> v(n);
  for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(seed + i * 7);
  return v;
}

static void TestInOrderNoLoss() {
  std::printf("[1] 无丢包按序交付\n");
  host::VideoSender* sp = nullptr;
  Link link;
  std::vector<std::vector<uint8_t>> sent;
  client::VideoReceiver rx([&](auto&) {}, [] {});
  link.rx = &rx;
  host::VideoSender tx([&](const uint8_t* d, size_t n) { link.pending.emplace_back(d, d + n); });
  tx.SetPacingRate(0);
  sp = &tx;
  for (int i = 0; i < 10; ++i) {
    auto f = MakeFrame(i == 0 ? 150'000 : 3000 + i * 1000, static_cast<uint8_t>(i));
    sent.push_back(f);
    tx.SendFrame(f.data(), f.size(), i == 0, 0, 1920, 1080);
    link.Deliver();
  }
  int got = 0;
  client::VideoReceiver::Frame fr;
  while (rx.PopFrame(&fr)) {
    CHECK(fr.data == sent[got]);
    CHECK(fr.key == (got == 0));
    CHECK(fr.width == 1920 && fr.height == 1080);
    got++;
  }
  CHECK(got == 10);
  (void)sp;
}

static void TestNackRecovery() {
  std::printf("[2] 5%% 随机丢包，NACK 全部恢复\n");
  Link link;
  host::VideoSender* txp = nullptr;
  uint32_t keyreqs = 0;
  client::VideoReceiver rx([&](const std::vector<uint32_t>& s) { txp->OnNack(s.data(), s.size()); },
                           [&] { keyreqs++; });
  link.rx = &rx;
  host::VideoSender tx([&](const uint8_t* d, size_t n) { link.pending.emplace_back(d, d + n); });
  txp = &tx;
  tx.SetPacingRate(0);
  tx.SetLossInjection(0.05);  // 只丢首发，重传必达
  std::vector<std::vector<uint8_t>> sent;
  for (int i = 0; i < 60; ++i) {
    auto f = MakeFrame(i == 0 ? 120'000 : 20'000, static_cast<uint8_t>(i));
    sent.push_back(f);
    tx.SendFrame(f.data(), f.size(), i == 0, 0, 1920, 1080);
    link.Deliver();
    for (int t = 0; t < 8; ++t) {  // 推进时间，触发 NACK
      link.now += 5'000;
      rx.Tick(link.now);
      link.Deliver();
    }
  }
  int got = 0;
  client::VideoReceiver::Frame fr;
  while (rx.PopFrame(&fr)) {
    CHECK(fr.data == sent[fr.id - 1]);
    got++;
  }
  auto ss = tx.stats();
  auto rs = rx.TakeStats();
  std::printf("  交付 %d/60 帧，重传 %llu 包，NACK %u，放弃 %u，关键帧请求 %u\n", got,
              static_cast<unsigned long long>(ss.resent), rs.nacks, rs.lost, keyreqs);
  CHECK(got == 60);
  CHECK(ss.resent > 0);
  CHECK(rs.lost == 0);
  CHECK(rs.frames_dropped == 0);
}

static void TestUnrecoverableLoss() {
  std::printf("[3] 整帧永久丢失 → 丢弃并请求关键帧，之后从关键帧恢复\n");
  Link link;
  uint32_t keyreqs = 0;
  client::VideoReceiver rx([&](auto&) {}, [&] { keyreqs++; });  // NACK 不响应，模拟重传也丢
  link.rx = &rx;
  int frame_no = 0;
  host::VideoSender tx([&](const uint8_t* d, size_t n) {
    if (frame_no == 3) return;  // 第 4 帧整帧丢
    link.pending.emplace_back(d, d + n);
  });
  tx.SetPacingRate(0);
  std::vector<int> delivered_ids;
  auto pump = [&] {
    client::VideoReceiver::Frame fr;
    while (rx.PopFrame(&fr)) delivered_ids.push_back(static_cast<int>(fr.id));
  };
  for (frame_no = 0; frame_no < 6; ++frame_no) {
    auto f = MakeFrame(5000, static_cast<uint8_t>(frame_no));
    tx.SendFrame(f.data(), f.size(), frame_no == 0, 0, 640, 480);
    link.Deliver();
    link.now += 16'000;
    rx.Tick(link.now);
    pump();
  }
  // 推进超过帧超时
  for (int t = 0; t < 20; ++t) {
    link.now += 20'000;
    rx.Tick(link.now);
  }
  pump();
  CHECK(delivered_ids.size() == 3);  // 1,2,3 交付；4 丢；5、6 是 P 帧，等关键帧期间丢弃
  CHECK(keyreqs >= 1);
  // 关键帧到达后恢复
  auto k = MakeFrame(8000, 99);
  tx.SendFrame(k.data(), k.size(), true, 0, 640, 480);
  link.Deliver();
  rx.Tick(link.now);
  pump();
  CHECK(!delivered_ids.empty() && delivered_ids.back() == 7);
  std::printf("  交付帧 id:");
  for (int id : delivered_ids) std::printf(" %d", id);
  std::printf("，关键帧请求 %u 次\n", keyreqs);
}

static void TestDuplicatesAndReorder() {
  std::printf("[4] 乱序与重复包\n");
  Link link;
  client::VideoReceiver rx([&](auto&) {}, [] {});
  link.rx = &rx;
  host::VideoSender tx([&](const uint8_t* d, size_t n) { link.pending.emplace_back(d, d + n); });
  tx.SetPacingRate(0);
  auto f = MakeFrame(10 * 1200 + 17, 5);
  tx.SendFrame(f.data(), f.size(), true, 0, 320, 240);
  // 倒序 + 每包重复一次
  std::vector<std::vector<uint8_t>> pk(link.pending.begin(), link.pending.end());
  link.pending.clear();
  for (auto it = pk.rbegin(); it != pk.rend(); ++it) {
    link.pending.push_back(*it);
    link.pending.push_back(*it);
  }
  link.Deliver();
  client::VideoReceiver::Frame fr;
  CHECK(rx.PopFrame(&fr));
  CHECK(fr.data == f);
  auto s = rx.TakeStats();
  CHECK(s.duplicates == pk.size());
}

static void TestPacing() {
  std::printf("[5] 限速：100 Mbps 下发 1 MB 约 80 ms\n");
  size_t sent_bytes = 0;
  host::VideoSender tx([&](const uint8_t*, size_t n) { sent_bytes += n; });
  tx.SetPacingRate(100'000'000);
  auto f = MakeFrame(1'000'000, 1);
  uint64_t t0 = NowUs();
  tx.SendFrame(f.data(), f.size(), true, 0, 1920, 1080);
  double ms = (NowUs() - t0) / 1000.0;
  std::printf("  用时 %.1f ms，发送 %zu 字节\n", ms, sent_bytes);
  CHECK(ms > 60 && ms < 160);
}

// 设备码 / 连接密码：HMAC 用 RFC 4231 测试向量 2 校验；设备码格式、密码规范化、两端算出的回答一致
static void TestDeviceAuth() {
  const char* key = "Jefe";
  const char* data = "what do ya want for nothing?";
  const auth::Key mac = auth::HmacSha256(key, 4, data, std::strlen(data));
  static const uint8_t kExpect[32] = {0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24,
                                      0x26, 0x08, 0x95, 0x75, 0xc7, 0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27,
                                      0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43};
  CHECK(std::memcmp(mac.data(), kExpect, 32) == 0);
  uint32_t id = 0;
  CHECK(auth::ParseId(L"123 456 789", &id) && id == 123456789);
  CHECK(auth::ParseId(L"123-456-789", &id) && id == 123456789);
  CHECK(!auth::ParseId(L"12345678", &id));
  CHECK(!auth::ParseId(L"023456789", &id));
  CHECK(!auth::ParseId(L"192.168.1.5", &id));
  CHECK(auth::FormatId(123456789) == L"123 456 789");
  for (int i = 0; i < 50; ++i) {
    const uint32_t n = auth::NewDeviceId();
    CHECK(n >= 100000000u && n <= 999999999u);
    // 随机密码 8 位，字母和数字都要有（和自定义密码同一条规则）
    const std::wstring pw = auth::NewPassword();
    CHECK(pw.size() == 8);
    CHECK(pw.find_first_of(L"0123456789") != std::wstring::npos);
    CHECK(pw.find_first_of(L"abcdefghijklmnopqrstuvwxyz") != std::wstring::npos);
  }
  CHECK(auth::NormalizePassword(L" AbC 12 ") == L"abc12");
  auth::Nonce nonce{};
  auth::RandomBytes(nonce.data(), nonce.size());
  const auth::Key a = auth::Proof(auth::DeriveKey(123456789, L"ab3k7x"), nonce);
  CHECK(auth::Equal(a, auth::Proof(auth::DeriveKey(123456789, L"AB3K7X"), nonce)));   // 大小写不敏感
  CHECK(!auth::Equal(a, auth::Proof(auth::DeriveKey(123456789, L"ab3k7y"), nonce)));  // 密码错
  CHECK(!auth::Equal(a, auth::Proof(auth::DeriveKey(123456780, L"ab3k7x"), nonce)));  // 设备码不同
}


// 剪贴板分块传输：双向 20% 随机丢包（含确认包），内容完整送达；传到一半来了新内容，只交付新的
static void TestClipTransfer() {
  struct Pkt { int to; wire::MsgType t; std::vector<uint8_t> b; };
  std::deque<Pkt> q;
  std::mt19937 rng(7);
  std::uniform_real_distribution<double> u(0, 1);
  std::vector<std::vector<uint8_t>> got_b;
  std::vector<wire::ClipFormat> got_f;
  ClipTransfer a([&](wire::MsgType t, const std::vector<uint8_t>& b) { q.push_back({1, t, b}); }, nullptr);
  ClipTransfer b([&](wire::MsgType t, const std::vector<uint8_t>& bd) { q.push_back({0, t, bd}); },
                 [&](wire::ClipFormat f, std::vector<uint8_t> d) { got_f.push_back(f); got_b.push_back(std::move(d)); });
  uint64_t now = 1'000'000;
  auto run = [&](double loss, int max_ms) {
    for (int ms = 0; ms < max_ms; ms += 10) {
      for (size_t k = q.size(); k-- > 0 && !q.empty();) {
        Pkt p = std::move(q.front());
        q.pop_front();
        if (u(rng) < loss) continue;
        ClipTransfer& dst = p.to == 1 ? b : a;
        if (p.t == wire::MsgType::ClipChunk) dst.OnChunk(p.b.data(), p.b.size(), now);
        else dst.OnAck(p.b.data(), p.b.size(), now);
      }
      now += 10'000;
      a.Tick(now);
      b.Tick(now);
      if (!a.sending() && q.empty()) return ms;
    }
    return -1;
  };
  auto img = MakeFrame(300'000, 3);  // 约 273 块
  a.Offer(wire::ClipFormat::Png, img, now);
  const int ms = run(0.2, 60'000);
  auto st = a.stats();
  std::printf("  300 KB 图片：%d ms（模拟时间）收齐，首发 %u 块，重发 %u 块\n", ms, st.chunks_sent, st.chunks_resent);
  CHECK(ms >= 0);
  CHECK(got_b.size() == 1 && got_b[0] == img && got_f[0] == wire::ClipFormat::Png);
  CHECK(st.sends_done == 1 && st.chunks_resent > 0);
  // 空文字也能传（复制了空字符串）
  a.Offer(wire::ClipFormat::Text, {}, now);
  run(0.0, 2000);
  CHECK(got_b.size() == 2 && got_b[1].empty() && got_f[1] == wire::ClipFormat::Text);
  // 传到一半被新内容顶掉：旧的不交付，新的完整到达
  auto big = MakeFrame(200'000, 9);
  a.Offer(wire::ClipFormat::Png, big, now);
  for (int i = 0; i < 5 && !q.empty(); ++i) {  // 只送出前几个包
    Pkt p = std::move(q.front());
    q.pop_front();
    if (p.to == 1 && p.t == wire::MsgType::ClipChunk) b.OnChunk(p.b.data(), p.b.size(), now);
  }
  const std::string txt = "你好 clipboard";
  a.Offer(wire::ClipFormat::Text, std::vector<uint8_t>(txt.begin(), txt.end()), now);
  run(0.2, 20'000);
  CHECK(got_b.size() == 3 && std::string(got_b[2].begin(), got_b[2].end()) == txt);
  // 对端发来的坏包（总长度和块数对不上、越界）直接丢
  wire::ClipChunkHdr bad{12345, 5000, 9, 3, wire::ClipFormat::Text, {}};
  b.OnChunk(reinterpret_cast<const uint8_t*>(&bad), sizeof(bad), now);
  CHECK(got_b.size() == 3);
  // 对端长时间不回应：20 秒后放弃
  a.Offer(wire::ClipFormat::Text, std::vector<uint8_t>(10, 'x'), now);
  q.clear();
  for (int i = 0; i < 2200; ++i) { now += 10'000; a.Tick(now); q.clear(); }
  CHECK(!a.sending() && a.stats().sends_failed >= 2);  // 被顶掉的那次 + 超时这次
}

// 加密握手（CPace）+ 逐包加密
static void TestSecure() {
  const uint32_t id = 123456789;
  const uint8_t hello[16] = {28, 0, 0, 0, 0, 0, 3, 0};
  sec::Sid sid;
  sec::Random(sid.data(), sid.size());
  // 1) 密码一致：两边算出同一套钥匙
  sec::Share host, cli;
  CHECK(sec::MakeShare(id, L"ab3k7x", sid, &host));
  CHECK(sec::MakeShare(id, L"ab3k7x", sid, &cli));
  CHECK(host.point != cli.point);  // 各自随机标量
  sec::SessionKeys kh, kc;
  CHECK(sec::DeriveSession(id, sid, host, cli.point, host.point, hello, sizeof(hello), &kh));
  CHECK(sec::DeriveSession(id, sid, cli, cli.point, host.point, hello, sizeof(hello), &kc));
  CHECK(sec::ConstantTimeEqual(kh.confirm, kc.confirm));
  CHECK(kh.c2h == kc.c2h && kh.h2c == kc.h2c && kh.c2h != kh.h2c);
  // 2) 密码错、设备码错、会话号错、Hello 被改：确认值都对不上
  auto confirm_with = [&](uint32_t did, const wchar_t* pw, const sec::Sid& s, const uint8_t* hl) {
    sec::Share c;
    sec::SessionKeys k;
    sec::MakeShare(did, pw, s, &c);
    sec::SessionKeys kh2;
    sec::DeriveSession(id, sid, host, c.point, host.point, hello, sizeof(hello), &kh2);  // 被控端按自己的参数算
    sec::DeriveSession(did, s, c, c.point, host.point, hl, 16, &k);
    return sec::ConstantTimeEqual(kh2.confirm, k.confirm);
  };
  CHECK(confirm_with(id, L"ab3k7x", sid, hello));
  CHECK(!confirm_with(id, L"ab3k7y", sid, hello));
  CHECK(!confirm_with(id + 1, L"ab3k7x", sid, hello));
  sec::Sid sid2 = sid;
  sid2[0] ^= 1;
  CHECK(!confirm_with(id, L"ab3k7x", sid2, hello));
  uint8_t hello2[16];
  std::memcpy(hello2, hello, 16);
  hello2[6] = 1;  // 改了 flags
  CHECK(!confirm_with(id, L"ab3k7x", sid, hello2));
  // 3) 恶意点：全零、反射（把被控端自己的点发回去）
  sec::Point zero{};
  sec::SessionKeys kx;
  CHECK(!sec::DeriveSession(id, sid, host, zero, host.point, hello, 16, &kx));
  CHECK(!sec::DeriveSession(id, sid, host, host.point, host.point, hello, 16, &kx));
  // 4) 加解密、篡改、重放、乱序、太旧
  sec::Channel c2h_send(kc.c2h, kc.h2c), h_recv(kh.h2c, kh.c2h);
  std::vector<uint8_t> msg(1245), pkt, out;
  for (size_t i = 0; i < msg.size(); ++i) msg[i] = static_cast<uint8_t>(i * 13);
  std::memcpy(msg.data(), "RRC1", 4);
  c2h_send.Seal(msg.data(), msg.size(), &pkt);
  CHECK(pkt.size() == msg.size() + sec::kOverhead);
  CHECK(pkt.size() <= wire::kMaxDatagram);
  CHECK(sec::IsSecurePacket(pkt.data(), pkt.size()));
  CHECK(std::search(pkt.begin(), pkt.end(), msg.begin() + 100, msg.begin() + 132) == pkt.end());  // 看不到明文
  CHECK(h_recv.Open(pkt.data(), pkt.size(), &out) && out == msg);
  CHECK(!h_recv.Open(pkt.data(), pkt.size(), &out));  // 重放
  std::vector<std::vector<uint8_t>> batch(3000);
  for (auto& b : batch) c2h_send.Seal(msg.data(), msg.size(), &b);
  CHECK(h_recv.Open(batch[10].data(), batch[10].size(), &out));
  CHECK(h_recv.Open(batch[5].data(), batch[5].size(), &out));  // 乱序在窗口内：收
  auto bad = batch[20];
  bad[60] ^= 0x01;  // 篡改密文
  CHECK(!h_recv.Open(bad.data(), bad.size(), &out));
  CHECK(h_recv.Open(batch[20].data(), batch[20].size(), &out));  // 篡改的没把原包挤掉
  auto bad2 = batch[21];
  bad2[20] ^= 0x01;  // 篡改计数器
  CHECK(!h_recv.Open(bad2.data(), bad2.size(), &out));
  CHECK(h_recv.Open(batch[2999].data(), batch[2999].size(), &out));
  CHECK(!h_recv.Open(batch[30].data(), batch[30].size(), &out));  // 落后 2048 以上：太旧
  sec::Channel wrong(kc.h2c, kc.c2h);  // 拿错方向的钥匙
  std::vector<uint8_t> p2;
  wrong.Seal(msg.data(), msg.size(), &p2);
  CHECK(!h_recv.Open(p2.data(), p2.size(), &out));
  // 5) 地址过滤
  auto ip = [](int a, int b, int c, int d) { return htonl(static_cast<uint32_t>(a << 24 | b << 16 | c << 8 | d)); };
  CHECK(sec::IsPrivateAddress(ip(192, 168, 1, 5)) && sec::IsPrivateAddress(ip(10, 0, 0, 1)));
  CHECK(sec::IsPrivateAddress(ip(172, 20, 3, 4)) && sec::IsPrivateAddress(ip(100, 109, 1, 2)));
  CHECK(sec::IsPrivateAddress(ip(127, 0, 0, 1)));
  CHECK(!sec::IsPrivateAddress(ip(8, 8, 8, 8)) && !sec::IsPrivateAddress(ip(172, 32, 0, 1)));
  CHECK(!sec::IsPrivateAddress(ip(100, 128, 0, 1)) && !sec::IsPrivateAddress(ip(1, 2, 3, 4)));
  // 5b) 别的组网工具的网段（Radmin 26.x/8、ZeroTier 自定义网段）在本机网卡网段里就算同一个网络
  {
    std::vector<net::LocalNet> nets(3);
    nets[0] = {ip(192, 168, 1, 20), 24, true, L"以太网"};
    nets[1] = {ip(26, 10, 20, 30), 8, false, L"Radmin VPN"};
    nets[2] = {ip(10, 147, 17, 5), 24, false, L"ZeroTier"};
    CHECK(net::OnLocalSubnet(ip(26, 200, 1, 2), nets));
    CHECK(!sec::IsPrivateAddress(ip(26, 200, 1, 2)));  // 以前就是被这条拒掉的
    CHECK(net::OnLocalSubnet(ip(10, 147, 17, 99), nets) && net::OnLocalSubnet(ip(192, 168, 1, 7), nets));
    CHECK(!net::OnLocalSubnet(ip(25, 1, 2, 3), nets) && !net::OnLocalSubnet(ip(8, 8, 8, 8), nets));
    const auto sweep = net::SweepTargets(nets, 2048);  // 只扫没网关、不大于 /22 的：ZeroTier 那 253 个
    CHECK(sweep.size() == 253);
    CHECK(std::find(sweep.begin(), sweep.end(), ip(10, 147, 17, 1)) != sweep.end());
    CHECK(std::find(sweep.begin(), sweep.end(), ip(10, 147, 17, 5)) == sweep.end());    // 不含自己
    CHECK(std::find(sweep.begin(), sweep.end(), ip(10, 147, 17, 255)) == sweep.end());  // 不含广播
    CHECK(std::find(sweep.begin(), sweep.end(), ip(192, 168, 1, 7)) == sweep.end());    // 有网关的家里网络不扫
    CHECK(net::SweepTargets(nets, 10).size() == 10);
    std::vector<net::LocalNet> tail(1);
    tail[0] = {ip(100, 101, 1, 2), 32, false, L"Tailscale"};
    CHECK(net::SweepTargets(tail, 2048).empty());
    CHECK(!net::LocalNets().empty());  // 本机至少有一块网卡
  }
  // 6) 速度：加密 + 解密 1200 字节的包
  sec::Channel s2(kc.c2h, kc.h2c), r2(kh.h2c, kh.c2h);
  const int kN = 20000;
  const uint64_t t0 = NowUs();
  int ok = 0;
  for (int i = 0; i < kN; ++i) {
    s2.Seal(msg.data(), msg.size(), &pkt);
    ok += r2.Open(pkt.data(), pkt.size(), &out) ? 1 : 0;
  }
  const double sec_ = (NowUs() - t0) / 1e6;
  CHECK(ok == kN);
  std::printf("  加密+解密 %d 个 %zu 字节包：%.0f ms，约 %.0f Mbps（单线程，两端各做一半）\n", kN, msg.size(),
              sec_ * 1000, kN * msg.size() * 8 / sec_ / 1e6);
  // 7) 握手耗时
  const uint64_t t1 = NowUs();
  for (int i = 0; i < 50; ++i) {
    sec::Share a, b;
    sec::MakeShare(id, L"ab3k7x", sid, &a);
    sec::MakeShare(id, L"ab3k7x", sid, &b);
    sec::SessionKeys k;
    sec::DeriveSession(id, sid, a, a.point, b.point, hello, 16, &k);
  }
  std::printf("  一次握手（单边：生成点 + 算密钥）约 %.2f ms\n", (NowUs() - t1) / 1000.0 / 100);
}

// 声音无损压缩——各种声音都要逐样本还原，压缩率记下来，单包不超过 MTU
static void TestAudioCodec() {
  std::mt19937 rng(7);
  constexpr int n = rc::wire::kAudioFrameSamples;
  auto roundtrip = [&](const char* name, const std::vector<int16_t>& pcm, int samples) {
    std::vector<uint8_t> enc;
    std::vector<int16_t> dec;
    const auto codec = rc::audio::Encode(pcm.data(), samples, &enc);
    const bool ok = rc::audio::Decode(codec, enc.data(), enc.size(), samples, &dec) &&
                    std::equal(dec.begin(), dec.end(), pcm.begin());
    CHECK(ok);
    CHECK(enc.size() <= static_cast<size_t>(samples) * 4);
    std::printf("  %-22s %4d 样本：%5zu 字节（原始 %d，%s）%s\n", name, samples, enc.size(), samples * 4,
                codec == rc::wire::AudioCodec::Lossless ? "无损压缩" : "原样 PCM", ok ? "还原一致" : "【不一致】");
    return enc.size();
  };
  std::vector<int16_t> pcm(n * 2);
  std::fill(pcm.begin(), pcm.end(), int16_t{0});
  roundtrip("静音", pcm, n);
  for (int i = 0; i < n; ++i) {  // 440 Hz + 1 kHz 正弦，左右不同
    pcm[2 * i] = static_cast<int16_t>(12000 * std::sin(i * 2 * 3.14159265 * 440 / 48000.0));
    pcm[2 * i + 1] = static_cast<int16_t>(9000 * std::sin(i * 2 * 3.14159265 * 1000 / 48000.0));
  }
  const size_t sine = roundtrip("正弦（音乐类）", pcm, n);
  CHECK(sine <= 1200);  // 平常的声音一包装得下
  std::uniform_int_distribution<int> full(-32768, 32767);
  for (auto& v : pcm) v = static_cast<int16_t>(full(rng));
  roundtrip("满幅白噪声", pcm, n);
  roundtrip("满幅白噪声（半包）", pcm, n / 2);
  for (int i = 0; i < n; ++i) {  // 极端：左右相反、贴着满幅跳
    pcm[2 * i] = (i & 1) ? 32767 : -32768;
    pcm[2 * i + 1] = (i & 1) ? -32768 : 32767;
  }
  roundtrip("满幅方波（反相）", pcm, n);
  std::normal_distribution<double> soft(0, 800);
  int16_t prev = 0;
  for (int i = 0; i < n; ++i) {
    prev = static_cast<int16_t>(std::clamp(prev * 0.95 + soft(rng), -32768.0, 32767.0));
    pcm[2 * i] = prev;
    pcm[2 * i + 1] = static_cast<int16_t>(prev / 2);
  }
  roundtrip("低频噪声（人声类）", pcm, n);
  // 坏数据：不能崩，返回 false
  std::vector<uint8_t> junk(40, 0xFF);
  std::vector<int16_t> out;
  CHECK(!rc::audio::Decode(rc::wire::AudioCodec::Lossless, junk.data(), junk.size(), n, &out));
  CHECK(!rc::audio::Decode(rc::wire::AudioCodec::Pcm16, junk.data(), junk.size(), n, &out));
}


// ---- 文件传输（D53～D56）----
static void TestFileList() {
  CHECK(SafeRelativePath(L"a.txt"));
  CHECK(SafeRelativePath(L"文件夹\\子 文件夹\\b.tar.gz"));
  CHECK(!SafeRelativePath(L"..\\x"));
  CHECK(!SafeRelativePath(L"a\\..\\x"));
  CHECK(!SafeRelativePath(L"C:\\x"));
  CHECK(!SafeRelativePath(L"\\x"));
  CHECK(!SafeRelativePath(L"a/b"));
  CHECK(!SafeRelativePath(L"x:stream"));
  CHECK(!SafeRelativePath(L"con.txt"));
  CHECK(!SafeRelativePath(L"dir\\COM1"));
  CHECK(!SafeRelativePath(L"a."));
  CHECK(!SafeRelativePath(L"a\\\\b"));
  CHECK(!SafeRelativePath(L""));

  FileList l;
  l.id = 77;
  l.purpose = wire::FilePurpose::Drop;
  l.drop_x = 100;
  l.drop_y = 65535;
  l.items = {{L"照片", 0, 1, wire::kFileAttrDir}, {L"照片\\一.jpg", 5000, 2, 0}, {L"空.bin", 0, 3, 0}};
  l.total = 5000;
  auto enc = EncodeFileList(l);
  FileList d;
  CHECK(DecodeFileList(enc.data(), enc.size(), &d));
  CHECK(d.id == 77 && d.purpose == wire::FilePurpose::Drop && d.drop_y == 65535 && d.items.size() == 3);
  CHECK(d.items[1].name == L"照片\\一.jpg" && d.items[1].size == 5000 && d.items[2].mtime == 3 && d.file_count() == 2);
  CHECK(!DecodeFileList(enc.data(), enc.size() - 1, &d));  // 截断
  {  // 「拖出来」的清单也认；不认识的用途不收
    FileList o = l;
    o.purpose = wire::FilePurpose::DragOut;
    auto e = EncodeFileList(o);
    CHECK(DecodeFileList(e.data(), e.size(), &d) && d.purpose == wire::FilePurpose::DragOut);
    o.purpose = static_cast<wire::FilePurpose>(9);
    e = EncodeFileList(o);
    CHECK(!DecodeFileList(e.data(), e.size(), &d));
  }
  auto bad = [&](FileList x) {
    auto e = EncodeFileList(x);
    return !DecodeFileList(e.data(), e.size(), &d);
  };
  FileList x = l;
  x.total = 4999;
  CHECK(bad(x));  // 总数对不上
  x = l;
  std::swap(x.items[0], x.items[1]);
  CHECK(bad(x));  // 文件排在它的文件夹前面
  x = l;
  x.items[2].name = L"..\\..\\Windows\\a.dll";
  CHECK(bad(x));  // 想写到外面去
  x = l;
  x.items[2].name = L"照片\\一.JPG";
  CHECK(bad(x));  // 重名（不分大小写）
  x = l;
  x.items[0].size = 1;
  CHECK(bad(x));  // 文件夹带大小
}

static void TestChunkFetcher() {
  std::mt19937 rng(11);
  std::uniform_real_distribution<double> u(0, 1);
  const auto data = MakeFrame(1'000'000 + 333, 9);
  ChunkFetcher f(data.size());
  std::vector<uint8_t> out;
  uint64_t now = 1'000'000;
  uint32_t total_resent = 0;
  std::deque<std::pair<uint64_t, uint32_t>> wire_q;  // 「网络」上的块：offset, len
  for (int step = 0; step < 20000 && out.size() < data.size(); ++step) {
    uint32_t re = 0;
    for (auto& r : f.Due(now, 256 * 1024, 300'000, &re)) {
      CHECK(r.offset % wire::kFileChunkPayload == 0 && r.length <= wire::kFileMaxReq);
      for (uint64_t o = r.offset; o < r.offset + r.length; o += wire::kFileChunkPayload)
        wire_q.push_back({o, static_cast<uint32_t>(std::min<uint64_t>(wire::kFileChunkPayload, data.size() - o))});
    }
    total_resent += re;
    std::shuffle(wire_q.begin(), wire_q.end(), rng);  // 乱序
    for (int k = 0; k < 40 && !wire_q.empty(); ++k) {
      auto [o, n] = wire_q.front();
      wire_q.pop_front();
      if (u(rng) < 0.1) continue;  // 丢 10%
      f.OnData(o, data.data() + o, n);
      if (u(rng) < 0.05) CHECK(!f.OnData(o, data.data() + o, n));  // 重复的不要
    }
    uint8_t buf[4096];
    while (size_t n = f.Take(buf, sizeof(buf))) out.insert(out.end(), buf, buf + n);
    now += 10'000;
  }
  CHECK(out == data);
  CHECK(total_resent > 0);
  uint8_t h1[32], h2[32];
  crypto_blake2b(h1, 32, data.data(), data.size());
  crypto_blake2b(h2, 32, out.data(), out.size());
  CHECK(std::memcmp(h1, h2, 32) == 0);
  // 格式不对的块不收
  ChunkFetcher g(5000);
  g.Due(now, 64 * 1024, 300'000, nullptr);
  CHECK(!g.OnData(1, data.data(), 1100));     // 没对齐
  CHECK(!g.OnData(0, data.data(), 1000));     // 长度不对
  CHECK(!g.OnData(5500, data.data(), 1100));  // 超出文件
  CHECK(g.OnData(4400, data.data() + 4400, 600));  // 最后一块 600 字节
  // 往后跳再读
  g.Seek(4400);
  uint8_t b2[1000];
  CHECK(g.Take(b2, sizeof(b2)) == 600 && std::memcmp(b2, data.data() + 4400, 600) == 0 && g.eof());
  // 限速：线路干净就加速；丢很多就降；线路排队（不丢包）也降，排队中等时不加速
  RateCtl rc;
  uint64_t t = 1'000'000;
  auto window = [&](uint32_t sent, uint32_t lost, uint32_t queue_us) {
    if (queue_us) rc.SetQueue(queue_us, t);
    rc.OnSent(sent);
    rc.OnLoss(lost);
    for (int k = 0; k < 40; ++k, t += 5'000) rc.Tick(t, true);  // 200 ms
  };
  const uint32_t k0 = rc.kbps();
  window(200, 0, 0);
  CHECK(rc.kbps() > k0);
  const uint32_t k1 = rc.kbps();
  window(200, 4, 0);  // 2% 随机丢包：不降
  CHECK(rc.kbps() >= k1);
  const uint32_t k2 = rc.kbps();
  window(200, 60, 0);  // 30%：降
  CHECK(rc.kbps() < k2);
  const uint32_t k3 = rc.kbps();
  window(200, 0, 30'000);  // 排队 30 ms：不加也不降
  CHECK(rc.kbps() == k3);
  window(200, 0, 80'000);  // 排队 80 ms：降
  CHECK(rc.kbps() < k3);
}

// 两个 FileService 在一个进程里对接（中间有丢包），拖放一棵文件夹过去，比对内容；再试源文件被改的情况
static void TestFileServiceLoopback() {
  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  const std::wstring root = std::wstring(tmp) + L"rc-tests-files-" + std::to_wstring(GetTickCount());
  const std::wstring src = root + L"\\源", dst = root + L"\\收";
  CreateDirectoryW(root.c_str(), nullptr);
  CreateDirectoryW(src.c_str(), nullptr);
  CreateDirectoryW(dst.c_str(), nullptr);
  CreateDirectoryW((src + L"\\相册").c_str(), nullptr);
  CreateDirectoryW((src + L"\\相册\\空文件夹").c_str(), nullptr);
  auto write = [](const std::wstring& p, const std::vector<uint8_t>& d) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD w = 0;
    if (!d.empty()) WriteFile(h, d.data(), static_cast<DWORD>(d.size()), &w, nullptr);
    CloseHandle(h);
  };
  auto read = [](const std::wstring& p) {
    std::vector<uint8_t> d;
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7};
    d.resize(GetFileSize(h, nullptr));
    DWORD r = 0;
    if (!d.empty()) ReadFile(h, d.data(), static_cast<DWORD>(d.size()), &r, nullptr);
    CloseHandle(h);
    return d;
  };
  const auto big = MakeFrame(3'000'000 + 17, 4), small = MakeFrame(1100, 5);
  write(src + L"\\相册\\大.bin", big);
  write(src + L"\\相册\\一块.bin", small);
  write(src + L"\\空.txt", {});
  write(dst + L"\\相册", {});  // 收方已有同名的东西 → 应该改名成「相册 (2)」

  struct Pkt { int to; wire::MsgType t; std::vector<uint8_t> b; };
  std::mutex qm;
  std::deque<Pkt> q;
  std::atomic<bool> stop{false};
  std::mt19937 rng(5);
  std::uniform_real_distribution<double> u(0, 1);
  FileService a([&](wire::MsgType t, const std::vector<uint8_t>& b) { std::lock_guard lk(qm); q.push_back({1, t, b}); }, "测试源");
  FileService b([&](wire::MsgType t, const std::vector<uint8_t>& bd) { std::lock_guard lk(qm); q.push_back({0, t, bd}); }, "测试收方");
  std::thread pump([&] {
    while (!stop) {
      Pkt p;
      {
        std::lock_guard lk(qm);
        if (q.empty()) p.to = -1;
        else {
          p = std::move(q.front());
          q.pop_front();
        }
      }
      if (p.to < 0) {
        Sleep(1);
        continue;
      }
      if (u(rng) < 0.05) continue;  // 两个方向都丢 5%
      (p.to == 1 ? b : a).HandlePacket(p.t, p.b.data(), p.b.size());
    }
  });
  a.SetPeer(true, true);
  b.SetPeer(true, true);
  b.drop_folder = [&](const FileList& l, std::wstring* where) {
    CHECK(l.drop_x == 1234 && l.drop_y == 4321);
    *where = L"测试文件夹";
    return dst;
  };
  std::atomic<int> result{-1};
  std::atomic<int> why{0};
  a.on_peer_result = [&](uint32_t, bool ok, wire::FileFail w, uint64_t bytes, uint32_t files) {
    CHECK(!ok || (bytes == big.size() + small.size() && files == 3));
    why = static_cast<int>(w);
    result = ok ? 1 : 0;
  };
  std::wstring err;
  const uint64_t t0 = NowUs();
  CHECK(a.Offer({src + L"\\相册", src + L"\\空.txt"}, wire::FilePurpose::Drop, 1234, 4321, &err) != 0);
  for (int i = 0; i < 600 && result < 0; ++i) Sleep(50);
  const double sec = (NowUs() - t0) / 1e6;
  CHECK(result == 1);
  CHECK(read(dst + L"\\相册 (2)\\大.bin") == big);
  CHECK(read(dst + L"\\相册 (2)\\一块.bin") == small);
  CHECK(read(dst + L"\\空.txt").empty());
  CHECK(GetFileAttributesW((dst + L"\\相册 (2)\\空文件夹").c_str()) & FILE_ATTRIBUTE_DIRECTORY);
  CHECK(GetFileAttributesW((dst + L"\\相册 (2)\\大.bin.blinkdesk-part").c_str()) == INVALID_FILE_ATTRIBUTES);
  const auto c = b.counters();
  std::printf("    拖放 3 MB（丢包 5%%）：%.1f 秒，重要 %llu 块\n", sec, static_cast<unsigned long long>(c.resent_chunks));

  // 源文件在发清单之后被改了：收方要报失败（Changed），不能留下半截文件
  write(src + L"\\变.bin", MakeFrame(200'000, 6));
  result = -1;
  CHECK(a.Offer({src + L"\\变.bin"}, wire::FilePurpose::Drop, 1234, 4321, &err) != 0);
  write(src + L"\\变.bin", MakeFrame(200'001, 7));
  for (int i = 0; i < 400 && result < 0; ++i) Sleep(50);
  CHECK(result == 0 && why == static_cast<int>(wire::FileFail::Changed));
  CHECK(GetFileAttributesW((dst + L"\\变.bin").c_str()) == INVALID_FILE_ATTRIBUTES);
  CHECK(GetFileAttributesW((dst + L"\\变.bin.blinkdesk-part").c_str()) == INVALID_FILE_ATTRIBUTES);

  // 源这边点「取消」：收方停下、删掉半截文件，源不弹「没传完」
  write(src + L"\\大文件.bin", MakeFrame(20'000'000, 8));
  result = -1;
  CHECK(a.Offer({src + L"\\大文件.bin"}, wire::FilePurpose::Drop, 1234, 4321, &err) != 0);
  FileService::Progress before;  // 前一份（被改的那份）失败后 4 秒内也会显示，等到显示的是这一份在传
  for (int i = 0; i < 300; ++i) {
    before = a.progress();
    if (before.can_cancel && before.done > 0) break;
    Sleep(50);
  }

  CHECK(before.outgoing && before.can_cancel && before.done > 0 && before.done < before.total);
  CHECK(a.CancelOutgoing() == 1);
  CHECK(a.CancelOutgoing() == 0);  // 再点一次没东西可取消
  const auto after = a.progress();
  CHECK(after.canceled && !after.can_cancel);
  bool cleaned = false;
  for (int i = 0; i < 100 && !cleaned; ++i) {
    Sleep(50);
    cleaned = GetFileAttributesW((dst + L"\\大文件.bin.blinkdesk-part").c_str()) == INVALID_FILE_ATTRIBUTES;
  }
  Sleep(1500);  // 收方报回来的「失败」也到了
  CHECK(cleaned);
  CHECK(GetFileAttributesW((dst + L"\\大文件.bin").c_str()) == INVALID_FILE_ATTRIBUTES);
  CHECK(result == -1);  // 取消了不回调（界面不弹「文件没传完」）
  std::printf("    取消：已传 %llu / %llu 字节时取消，收方半截文件已删\n", static_cast<unsigned long long>(before.done),
              static_cast<unsigned long long>(before.total));

  // 断开后读：马上失败，不卡住
  b.SetPeer(false, false);
  stop = true;
  pump.join();
  // 清理临时文件
  SHFILEOPSTRUCTW op{};
  std::wstring from = root + L'\0';
  op.wFunc = FO_DELETE;
  op.pFrom = from.c_str();
  op.fFlags = FOF_NO_UI;
  SHFileOperationW(&op);
}

// 按键 / 按钮带序号重发 3 遍，被控端只执行比上一个大的
void TestInputSeq() {
  auto mk = [](wire::InputKind k, uint16_t s, bool tag = true) {
    wire::InputMsg m{};
    m.kind = k;
    if (tag) rc::SetInputSeq(&m, s);
    return m;
  };
  rc::InputSeqFilter f;
  const auto down = mk(wire::InputKind::MouseButton, 7), up = mk(wire::InputKind::MouseButton, 8);
  CHECK(f.Accept(down));
  CHECK(!f.Accept(down));  // 重发：丢掉
  CHECK(f.Accept(up));
  CHECK(!f.Accept(down));  // 迟到的「按下」排在「松开」后面：丢掉，不会把键卡住
  CHECK(!f.Accept(up));
  CHECK(f.Accept(mk(wire::InputKind::MouseMoveAbs, 0, false)));  // 不带序号的照常
  // 序号绕回
  rc::InputSeqFilter g;
  CHECK(g.Accept(mk(wire::InputKind::KeyDown, 65535)));
  CHECK(g.Accept(mk(wire::InputKind::KeyUp, 1)));
  CHECK(!g.Accept(mk(wire::InputKind::KeyDown, 65535)));
  // 新连接清零后从任何序号开始都收
  g.Reset();
  CHECK(g.Accept(mk(wire::InputKind::KeyDown, 3)));
  CHECK(rc::InputNeedsSeq(wire::InputKind::ReleaseAll) && !rc::InputNeedsSeq(wire::InputKind::MouseMoveAbs) &&
        !rc::InputNeedsSeq(wire::InputKind::Probe));
}

// 资源管理器地址栏文字 → 路径
void TestAddressText() {
  CHECK(rc::host::PathFromAddressText(L"地址: C:\\Users\\a\\新建文件夹") == L"C:\\Users\\a\\新建文件夹");
  CHECK(rc::host::PathFromAddressText(L"Address: D:\\") == L"D:\\");
  CHECK(rc::host::PathFromAddressText(L"地址: E:") == L"E:\\");
  CHECK(rc::host::PathFromAddressText(L"Address: \\\\nas\\share\\x ") == L"\\\\nas\\share\\x");
  CHECK(rc::host::PathFromAddressText(L"地址: 此电脑").empty());
  CHECK(rc::host::PathFromAddressText(L"Address: Quick access").empty());
}

// ---- 手动演示：rc-tests --drag-demo 文件或文件夹… ----
// 开一个小窗口，在它上面按住左键拖到窗口外面：本进程里两个 FileService 对接（像控制端和被控端），
// 「被控端」发一份 DragOut 清单，「控制端」收到后用 RemoteFilesClipboard::StartDrag 在本机接着拖 —— 和正式流程同一套代码，
// 落到资源管理器的哪个文件夹，文件就进哪里
namespace drag_demo {
FileService* g_src = nullptr;
std::vector<std::wstring> g_paths;
bool g_held = false, g_asked = false;
LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  switch (m) {
    case WM_LBUTTONDOWN:
      g_held = true;
      g_asked = false;
      SetCapture(h);
      return 0;
    case WM_LBUTTONUP:
      g_held = false;
      ReleaseCapture();
      return 0;
    case WM_CAPTURECHANGED:
      g_held = false;
      return 0;
    case WM_MOUSEMOVE: {
      if (!g_held || g_asked) return 0;
      POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
      RECT rc;
      GetClientRect(h, &rc);
      if (PtInRect(&rc, p)) return 0;
      g_asked = true;
      std::printf("    拖出了窗口：发 DragOut 清单\n");
      std::thread([] {
        std::wstring err;
        if (!g_src->Offer(g_paths, wire::FilePurpose::DragOut, 0, 0, &err)) std::printf("    清单没建成\n");
      }).detach();
      return 0;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT rc;
      GetClientRect(h, &rc);
      DrawTextW(dc, L"在这里按住左键，拖到外面的文件夹里", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}
}  // namespace drag_demo

// ---- 手动演示的接收窗口：rc-tests --drop-sink 文件夹 ----
// 像资源管理器一样收「虚拟文件」（FILEGROUPDESCRIPTORW + FILECONTENTS），写进给定文件夹。另起一个进程，测跨进程拖放
namespace drop_sink {
std::wstring g_dir;
class Target final : public IDropTarget {
 public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** pv) override {
    if (iid == IID_IUnknown || iid == IID_IDropTarget) {
      *pv = static_cast<IDropTarget*>(this);
      AddRef();
      return S_OK;
    }
    *pv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
  ULONG STDMETHODCALLTYPE Release() override { return --ref_; }
  HRESULT STDMETHODCALLTYPE DragEnter(IDataObject*, DWORD, POINTL, DWORD* e) override {
    *e = DROPEFFECT_COPY;
    std::printf("    接收窗口：拖进来了\n");
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* e) override {
    *e = DROPEFFECT_COPY;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DragLeave() override { return S_OK; }
  HRESULT STDMETHODCALLTYPE Drop(IDataObject* d, DWORD, POINTL, DWORD* e) override {
    *e = DROPEFFECT_COPY;
    const CLIPFORMAT fd = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    const CLIPFORMAT fc = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    FORMATETC f{fd, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM m{};
    if (FAILED(d->GetData(&f, &m))) {
      std::printf("    接收窗口：拿不到文件清单\n");
      return S_OK;
    }
    auto* g = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(m.hGlobal));
    const UINT n = g->cItems;
    std::vector<FILEDESCRIPTORW> items(g->fgd, g->fgd + n);
    GlobalUnlock(m.hGlobal);
    ReleaseStgMedium(&m);
    std::printf("    接收窗口：放下了 %u 项\n", n);
    for (UINT i = 0; i < n; ++i) {
      const std::wstring path = g_dir + L"\\" + items[i].cFileName;
      if (items[i].dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        CreateDirectoryW(path.c_str(), nullptr);
        continue;
      }
      FORMATETC c{fc, nullptr, DVASPECT_CONTENT, static_cast<LONG>(i), TYMED_ISTREAM};
      STGMEDIUM s{};
      if (FAILED(d->GetData(&c, &s))) {
        std::printf("    第 %u 项拿不到内容\n", i);
        continue;
      }
      HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
      std::vector<uint8_t> buf(65536);
      ULONG got = 0;
      uint64_t total = 0;
      HRESULT hr;
      while (SUCCEEDED(hr = s.pstm->Read(buf.data(), static_cast<ULONG>(buf.size()), &got)) && got) {
        DWORD put = 0;
        WriteFile(h, buf.data(), got, &put, nullptr);
        total += got;
      }
      CloseHandle(h);
      ReleaseStgMedium(&s);
      std::printf("    写好 %ls（%llu 字节%s）\n", items[i].cFileName, static_cast<unsigned long long>(total),
                  FAILED(hr) ? "，读出错" : "");
    }
    std::fflush(stdout);
    return S_OK;
  }

 private:
  std::atomic<ULONG> ref_{1};
};
LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  if (m == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    DrawTextW(dc, L"拖到这里", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    EndPaint(h, &ps);
    return 0;
  }
  if (m == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}
}  // namespace drop_sink

static int DropSink(const std::wstring& dir) {
  FreeConsole();  // 不要黑色控制台窗口（输出已重定向时照样写得进文件）
  OleInitialize(nullptr);
  drop_sink::g_dir = dir;
  WNDCLASSW wc{};
  wc.lpfnWndProc = drop_sink::Proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = L"RcDropSink";
  RegisterClassW(&wc);
  HWND w = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"接收演示", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 600, 60, 360, 260,
                           nullptr, nullptr, wc.hInstance, nullptr);
  drop_sink::Target t;
  RegisterDragDrop(w, &t);
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  OleUninitialize();
  return 0;
}

static int DragDemo(
std::vector<std::wstring> paths) {
  OleInitialize(nullptr);
  std::mutex qm;
  struct Pkt { int to; wire::MsgType t; std::vector<uint8_t> b; };
  std::deque<Pkt> q;
  std::atomic<bool> stop{false};
  FileService a([&](wire::MsgType t, const std::vector<uint8_t>& b) { std::lock_guard lk(qm); q.push_back({1, t, b}); }, "演示被控端");
  FileService b([&](wire::MsgType t, const std::vector<uint8_t>& bd) { std::lock_guard lk(qm); q.push_back({0, t, bd}); }, "演示控制端");
  std::thread pump([&] {
    while (!stop) {
      Pkt p{-1, {}, {}};
      {
        std::lock_guard lk(qm);
        if (!q.empty()) {
          p = std::move(q.front());
          q.pop_front();
        }
      }
      if (p.to < 0) {
        Sleep(1);
        continue;
      }
      (p.to == 1 ? b : a).HandlePacket(p.t, p.b.data(), p.b.size());
    }
  });
  a.SetPeer(true, true);
  b.SetPeer(true, true);
  drag_demo::g_src = &a;
  drag_demo::g_paths = std::move(paths);
  WNDCLASSW wc{};
  wc.lpfnWndProc = drag_demo::Proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = L"RcDragDemo";
  RegisterClassW(&wc);
  HWND w = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"拖出演示", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60, 60, 360, 200,
                           nullptr, nullptr, wc.hInstance, nullptr);
  const DWORD ui = GetCurrentThreadId();
  {
    RemoteFilesClipboard clip(&b);
    b.on_drag_list = [&](std::shared_ptr<const FileList> l) {
      std::printf("    控制端收到清单 #%u：%u 个文件，开始本机拖放\n", l->id, l->file_count());
      clip.StartDrag(std::move(l), ui, [](bool dragged, DWORD effect) {
        std::printf("    本机拖放结束：%s，效果 %lu\n", dragged ? "拖了" : "左键已松开，放进了剪贴板", effect);
      });
    };
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    b.on_drag_list = nullptr;
  }
  (void)w;
  stop = true;
  pump.join();
  return 0;
}

int main() {
  {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 3 && std::wstring(argv[1]) == L"--drag-demo") return DragDemo(std::vector<std::wstring>(argv + 2, argv + argc));
    if (argc >= 3 && std::wstring(argv[1]) == L"--drop-sink") return DropSink(argv[2]);
  }
  TestInOrderNoLoss();
  TestNackRecovery();
  TestUnrecoverableLoss();
  TestDuplicatesAndReorder();
  TestPacing();
  std::printf("[6] 设备码 / 连接密码\n");
  TestDeviceAuth();
  std::printf("[7] 剪贴板分块传输\n");
  TestClipTransfer();
  std::printf("[8] 加密握手 / 逐包加密\n");
  TestSecure();
  std::printf("[9] 声音无损压缩\n");
  TestAudioCodec();
  std::printf("[10] 文件清单 / 路径检查\n");
  TestFileList();
  std::printf("[11] 文件分块拉取 + 校验（丢包、乱序、重复）\n");
  TestChunkFetcher();
  std::printf("[12] 文件传输两端对接（拖放一个文件夹、源文件被改）\n");
  TestFileServiceLoopback();
  std::printf("[13] 按键 / 按钮序号去重\n");
  TestInputSeq();
  std::printf("[14] 资源管理器地址栏取路径\n");
  TestAddressText();
  if (g_fail) {
    std::printf("\n共 %d 处失败\n", g_fail);
    return 1;
  }
  std::printf("\n全部通过\n");
  return 0;
}
