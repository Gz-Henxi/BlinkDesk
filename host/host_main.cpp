// rc-host：被控端（M1）。采集 → 编码 → UDP 发送；接收键鼠并用 SendInput 注入。
// 用法见 --help。
#include <windows.h>
#include <timeapi.h>

#include <algorithm>
#include <map>
#include <memory>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <cwctype>

#include "common/audio_codec.h"
#include "common/clipboard_sync.h"
#include "common/clock.h"
#include "common/device_auth.h"
#include "common/file_clipboard.h"
#include "common/file_transfer.h"
#include "common/input_seq.h"
#include "common/log.h"
#include "common/version.h"
#include "common/net_scope.h"
#include "common/secure_channel.h"
#include "common/realtime.h"
#include "common/udp_socket.h"
#include "host/audio/loopback_capture.h"
#include "host/capture/capturer.h"
#include "host/cursor_hide.h"
#include "host/drop_folder.h"
#include "host/encode/encoder.h"
#include "host/firewall_check.h"
#include "host/host_panel.h"
#include "host/input/sendinput_injector.h"
#include "host/probe_window.h"
#include "host/transport/video_sender.h"
#include "host/vdd/parsec_vdd.h"
#include "host/vdd/vdd_install.h"
#include "host/service.h"
#include "host/input_desktop.h"
#include "protocol/rc_wire.h"

using namespace rc;
using namespace rc::host;

namespace {

constexpr uint32_t kBuild = kInternalBuild;  // 见 common/version.h
constexpr uint64_t kPeerTimeoutUs = 5'000'000;

struct Options {
  uint16_t port = wire::kDefaultPort;
  int display = 0;
  std::wstring display_name;  // 按显示器设备名认屏（例 DISPLAY2），显示器增减后编号会变，名字不变
  // 默认每块显示器一路（端口依次 +1，子进程）；--display N 只开一块（子进程也用这个）
  // 用户直接双击 rc-host.exe 时没走脚本，第二块屏没开出来，所以改成程序默认
  bool all_displays = true;
  std::string encoder = "auto";
  int fps = 0;                       // 0 = 跟随被采集显示器的刷新率（上限 240）
  // 码率：最高 100 Mbps，从 20 Mbps 起步，线路干净时每秒 +10% 往上探，丢包就降。
  // 内部版本 8 一上来就 50 Mbps，被控端上行小的时候丢包 30～50%，码率一路降到 1 Mbps，画面糊、发紫
  uint32_t bitrate_kbps = 60000;     // 最高
  uint32_t start_bitrate_kbps = 20000;
  uint32_t min_bitrate_kbps = 1000;
  uint64_t pace_mbps = 200;          // 限速上限；实际按「目标码率 × 2.5」发，见 PaceFor
  bool gdi = false;
  bool probe = false;
  double loss = 0;
  bool list = false;
  bool clipboard = true;  // 剪贴板同步；分屏子进程不管剪贴板，由主进程统一收发
  std::vector<VirtualMode> virtual_modes;  // --virtual：新建虚拟屏并只串流它们
};

bool g_is_child = false;  // 分屏子进程（--child）：只串流自己那块，不处理「+」

void PrintHelp() {
  std::printf(
      "rc-host（被控端 M1）\n"
      "  --port N          监听 UDP 端口（默认 %u）\n"
      "  （默认）          每块显示器各一路：第 N 块用端口 +N（控制端配合 --screens）\n"
      "  --display N       只采集第 N 块显示器（用 --list 查看编号）\n"
      "  --encoder X       auto | nvenc | openh264（默认 auto：NVIDIA 显卡用 NVENC，否则 OpenH264）\n"
      "  --fps N           帧率上限（默认跟随显示器刷新率，最高 240）\n"
      "  --bitrate K       最高码率 kbps（默认 60000；从 20000 起步，线路干净时自动往上加，丢包时降）\n"
      "  --pace M          发送限速上限 Mbps（默认 200，0 = 不限；实际按目标码率 2.5 倍平滑发送）\n"
      "  --gdi             强制 GDI 采集（排查 DDA 问题用）\n"
      "  --probe           显示左上角延迟探针色块（配合控制端 --measure）\n"
      "  --loss R          丢包注入比例 0~1（测试 NACK 用，例如 0.05）\n"
      "  --list            列出显示器后退出\n"
      "  --virtual SPEC    新建虚拟屏并只串流它们，从左到右排列，例：--virtual 2560x1440@60,2560x1440@60\n"
      "                    需要先安装 Parsec 虚拟显示器驱动；关掉被控端后虚拟屏自动消失\n",
      wire::kDefaultPort);
}

bool ParseArgs(int argc, wchar_t** argv, Options* o) {
  for (int i = 1; i < argc; ++i) {
    std::wstring a = argv[i];
    auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
    if (a == L"--port") o->port = static_cast<uint16_t>(_wtoi(next().c_str()));
    else if (a == L"--display") {
      std::wstring v = next();
      if (v == L"all") {
        o->all_displays = true;
      } else {
        o->all_displays = false;
        o->display = _wtoi(v.c_str());
      }
    }
    else if (a == L"--encoder") o->encoder = log::Narrow(next());
    else if (a == L"--fps") o->fps = _wtoi(next().c_str());
    else if (a == L"--bitrate") o->bitrate_kbps = static_cast<uint32_t>(_wtoi(next().c_str()));
    else if (a == L"--pace") o->pace_mbps = static_cast<uint64_t>(_wtoi(next().c_str()));
    else if (a == L"--gdi") o->gdi = true;
    else if (a == L"--probe") o->probe = true;
    else if (a == L"--loss") o->loss = _wtof(next().c_str());
    else if (a == L"--list") o->list = true;
    else if (a == L"--no-clipboard") o->clipboard = false;
    else if (a == L"--child") g_is_child = true;
    else if (a == L"--display-name") o->display_name = next();
    else if (a == L"--virtual") {
      o->virtual_modes = ParseVirtualModes(next());
      if (o->virtual_modes.empty()) {
        std::printf("--virtual 格式不对，例：--virtual 2560x1440@60,2560x1440@60\n");
        return false;
      }
    }
    else { PrintHelp(); return false; }
  }
  if (o->fps < 0 || o->fps > 240) o->fps = 0;
  return true;
}

// ---------------- 共享状态 ----------------
struct Shared {
  std::mutex mu;
  Endpoint peer;
  uint64_t peer_heard_us = 0;
  bool peer_clip = false;  // 当前控制端要不要剪贴板（Hello 里带的）
  bool peer_audio = false;  // 当前控制端要声音（Hello 带 kHelloFlagAudio）
  bool audio_on = true;     // 控制端没静音（AudioCtrl）
  bool host_mute = false;   // 控制端要被控电脑自己别出声
  // 加密通道：和 peer 一起设置、一起清空。发往控制端的包一律经它加密；收到的包解得开才算控制端发的
  std::shared_ptr<sec::Channel> chan;
  sec::Sid sid{};             // 这次连接的会话号：控制端重发同一个 Hello 时据此补发 HelloAck
  sec::Key32 confirm{};
  std::atomic<bool> streaming{false};
  std::atomic<bool> paused{false};  // 控制端没在看这一路（标签页没选中）：不采集编码、不发画面
  std::atomic<bool> want_key{false};
  // 新控制端连上、或切回这一路时重建采集器。实机：屏幕 2 画面冻住，被控端那块屏其实在变，
  // 重开控制端也不好（被控端服务一直开着，旧的桌面复制对象一直不出新帧）。重建一次就会先给一张当前画面
  std::atomic<bool> rebuild_cap{false};
  std::atomic<bool> refresh_cap{false};  // 切回这一路：只重建桌面复制（保留编码器，切屏不变慢）
  std::atomic<uint32_t> target_kbps{0};
  std::atomic<uint32_t> width{0}, height{0};
  std::atomic<uint8_t> encoder_kind{0};
  std::atomic<bool> quit{false};
  HWND probe_hwnd = nullptr;
};

Shared g;
Options opt;

// ---------------- 设备码 + 连接密码 ----------------
// 只在收包线程里用，不用加锁
auth::DeviceCreds g_creds;  // 设备码启动时读；密码每次校验时重读（界面「修改」密码马上生效）
std::atomic<int> g_stream_count{1};  // 告诉查找方有几块屏（「+」加虚拟屏后会变）
// 默认不再按地址段拒绝。学 RustDesk（它的局域网查找去掉了「只认私网地址」，见 issue 4663）和 Sunshine（地址段只用来选加密方式，不拒连接）：
// 能不能连交给密码（CPace，密码不在网上传、抓包也猜不出）+ 输错锁定（每个地址 1 分钟错 5 次锁 1 分钟、合计 30 次全部暂停）。
// 按地址段拦只会把「网段不常见」的组网工具误拦掉（Radmin 26.x、Hamachi 25.x、自定义网段的 ZeroTier……），一个工具一个工具地补不完。
// 想只让局域网 / 组网工具里的电脑连：host.ini [security] only_local=1（以前的 allow_public 不再起作用）
bool g_only_local = false;
bool g_test_all_public = false;  // 只给自测用：环境变量 RC_TEST_ALL_PUBLIC=1 时把所有来源都当成外网地址，好测 only_local 拒绝那条路

// 来的地址算不算「同一个网络」。以前只认局域网段和 100.64/10（Tailscale），
// 别的组网工具不一定用这些网段（Radmin VPN 是 26.x、Hamachi 是 25.x，ZeroTier 也能自己设），一律被当公网拒掉。
// 现在只要对方在本机某块网卡的网段里（组网工具都会装一块虚拟网卡）就算。网卡列表 10 秒更新一次；
// 碰到不认识的再立刻查一次（被控端开着时才打开组网工具的情况）。只在收包线程里用
std::vector<net::LocalNet> g_local_nets;
ULONGLONG g_local_nets_at = 0;
bool SameNetwork(uint32_t addr_be) {
  if (sec::IsPrivateAddress(addr_be)) return true;
  const ULONGLONG now = GetTickCount64();
  if (g_local_nets_at == 0 || now - g_local_nets_at > 10'000) {
    g_local_nets = net::LocalNets();
    g_local_nets_at = now;
  } else if (!net::OnLocalSubnet(addr_be, g_local_nets) && now - g_local_nets_at > 2'000) {
    g_local_nets = net::LocalNets();
    g_local_nets_at = now;
  }
  return net::OnLocalSubnet(addr_be, g_local_nets);
}

// 加密握手（CPace）：被控端给每个来连的地址一个会话号和自己的点，控制端回自己的点和确认值
struct PendingChallenge {
  sec::Sid sid{};
  std::shared_ptr<sec::Share> share;
  uint64_t at_us = 0;
};
struct FailInfo {
  int fails = 0;
  uint64_t first_us = 0, locked_until_us = 0;
};
std::map<uint64_t, PendingChallenge> g_challenges;  // 按「IP+端口」
std::map<uint32_t, FailInfo> g_fails;               // 按 IP：1 分钟内错 5 次锁 1 分钟
FailInfo g_fails_all;                               // 所有地址合计：1 分钟内错 30 次，全部暂停 1 分钟（防多地址轮流猜）

uint64_t EpKey(const Endpoint& e) { return (static_cast<uint64_t>(e.addr.sin_addr.s_addr) << 16) | e.addr.sin_port; }

enum class AuthResult { Ok, Challenge, Failed, Locked, Old };

bool CountFail(FailInfo* f, uint64_t now, int limit) {
  constexpr uint64_t kMin = 60'000'000;
  if (now - f->first_us > kMin) {
    f->fails = 0;
    f->first_us = now;
  }
  if (++f->fails >= limit) {
    f->locked_until_us = now + kMin;
    return true;
  }
  return false;
}

// 校验 Hello（hello = HelloMsg 原始字节）和后面带的 HelloAuth2。
// 没带、或会话号对不上 → 发（或重发）握手；对上了 → 算会话密钥并比对确认值
AuthResult CheckHelloAuth(const Endpoint& from, const uint8_t* hello, const uint8_t* extra, size_t extra_len,
                          uint64_t now, wire::SecureChallengeMsg* chal, sec::SessionKeys* keys, sec::Sid* sid_out) {
  constexpr uint64_t kMin = 60'000'000;
  wire::HelloMsg hm;
  std::memcpy(&hm, hello, sizeof(hm));
  if (hm.client_build < 28 || !(hm.flags & wire::kHelloFlagSecure)) return AuthResult::Old;
  FailInfo& f = g_fails[from.addr.sin_addr.s_addr];
  if (f.locked_until_us > now || g_fails_all.locked_until_us > now) return AuthResult::Locked;
  const uint64_t key = EpKey(from);
  auto it = g_challenges.find(key);
  if (extra_len >= sizeof(wire::HelloAuth2) && it != g_challenges.end() && now - it->second.at_us < kMin) {
    wire::HelloAuth2 ha;
    std::memcpy(&ha, extra, sizeof(ha));
    if (std::memcmp(ha.sid, it->second.sid.data(), sizeof(ha.sid)) == 0) {
      const PendingChallenge pc = it->second;
      g_challenges.erase(it);  // 一次一用：同一个会话号只能试一次密码
      sec::Point ya, yb = pc.share->point;
      std::memcpy(ya.data(), ha.point, ya.size());
      sec::Key32 confirm;
      std::memcpy(confirm.data(), ha.confirm, confirm.size());
      if (sec::DeriveSession(g_creds.id, pc.sid, *pc.share, ya, yb, hello, sizeof(wire::HelloMsg), keys) &&
          sec::ConstantTimeEqual(keys->confirm, confirm)) {
        f = {};
        *sid_out = pc.sid;
        return AuthResult::Ok;
      }
      const bool ip_locked = CountFail(&f, now, 5);
      const bool all_locked = CountFail(&g_fails_all, now, 30);
      log::Conn("{} 连接密码不对（这个地址 1 分钟内第 {} 次）", from.ToString(), f.fails);
      if (ip_locked) log::Warn("{} 密码错误太多次，锁定 1 分钟", from.ToString());
      if (all_locked) log::Warn("1 分钟内各地址合计输错 {} 次，暂停接受所有新连接 1 分钟", g_fails_all.fails);
      return AuthResult::Failed;
    }
  }
  if (g_challenges.size() > 256) g_challenges.clear();  // 防止被大量地址撑爆
  auto& pc = g_challenges[key];
  if (!pc.share || now - pc.at_us > 2'000'000) {  // 2 秒内重复的 Hello 发同一个握手，网络慢时不会一直对不上
    auth::DeviceCreds c = g_creds;
    auth::LoadCreds(&c);
    pc.share = std::make_shared<sec::Share>();
    bool ok = false;
    for (int i = 0; i < 4 && !ok; ++i) {
      sec::Random(pc.sid.data(), pc.sid.size());
      ok = sec::MakeShare(g_creds.id, c.password, pc.sid, pc.share.get());
    }
    pc.at_us = now;
  }
  std::memcpy(chal->sid, pc.sid.data(), sizeof(chal->sid));
  chal->device_id = g_creds.id;
  std::memcpy(chal->point, pc.share->point.data(), sizeof(chal->point));
  return AuthResult::Challenge;
}

// 加密后发给当前控制端。lock_held = 调用方已经拿着 g.mu
void SendSealed(UdpSocket* sock, const uint8_t* d, size_t n, bool lock_held = false) {
  Endpoint to;
  std::shared_ptr<sec::Channel> ch;
  if (lock_held) {
    to = g.peer;
    ch = g.chan;
  } else {
    std::lock_guard lk(g.mu);
    to = g.peer;
    ch = g.chan;
  }
  if (!to.valid || !ch) return;
  thread_local std::vector<uint8_t> out;
  ch->Seal(d, n, &out);
  sock->SendTo(to, out.data(), out.size());
}

std::unique_ptr<FileService> g_files;              // 每个被控端进程都有（拖放落到哪块屏就由那块屏的进程收）
std::unique_ptr<RemoteFilesClipboard> g_fileclip;  // 只有主进程有（剪贴板只在主进程同步）
CursorHider g_cursor;                              // 控制时把被控端指针换成透明

// 被控端侧边栏。「断开」在侧边栏线程里只置标志，收包线程下一轮处理（要拿 g.mu、发加密包）
std::atomic<bool> g_kick{false};
uint32_t g_kick_ip = 0;      // 刚被踢掉的控制端 IP：10 秒内它再发 Hello 直接回 Kicked（收包线程用）
uint64_t g_kick_until = 0;
uint64_t g_peer_since = 0;   // 这次连接什么时候连上的（g.mu 保护）

// 侧边栏上文件传输那一行（主进程才有；拖到别的屏由那块屏的子进程收，这里看不到）
std::wstring PanelFilesLine(const FileService::Progress& p, float* frac) {
  if (!p.show) return {};
  if (p.canceled || p.failed) return p.outgoing ? L"文件没传完" : L"文件没收完";
  if (p.finished) return std::format(L"{} {} 个文件", p.outgoing ? L"已传给对方" : L"已收到", p.files);
  *frac = p.total ? static_cast<float>(static_cast<double>(p.done) / static_cast<double>(p.total)) : 0.0f;
  return std::format(L"{} {} 个文件  {}%", p.outgoing ? L"正在传给对方" : L"正在接收", p.files, static_cast<int>(*frac * 100));
}

void RemoveAddedScreens();

// 断开当前控制端（调用方拿着 g.mu）
void DropPeerLocked() {
  RemoveAddedScreens();  // 这次连接里用「+」加的虚拟屏，断开就拔掉
  if (!g_is_child) PanelSetPrivacy(false);  // 隐私屏跟着关
  g.peer = {};
  g.paused = false;
  g.chan.reset();
  g.peer_clip = false;
  g.peer_audio = false;
  g.audio_on = true;
  g.host_mute = false;
  g.streaming = false;
  if (g_files) g_files->SetPeer(false, false);
  if (g_fileclip) g_fileclip->Clear();  // 对方的文件粘贴不了了，别留在剪贴板里
}

// ---------------- 码率升降档（FR-204 M1 简化版，完整 BWE 在 M4） ----------------
// 每 500 ms 一个统计窗口。
// 内部版本 30 改：实机 2560×1440 双屏，码率每秒 +10% 一路涨到 25～36 Mbps，
// 线路一到这个量就一阵阵丢 15%～64% 的包，每次都要等 2～3 秒才降下来，画面一卡一卡。现在：
// - 丢包 > 10%：立刻砍一半；丢包 2%～10%：降到 80%（都是 1 秒内只降一次）
// - 记住「出事的码率」当天花板（取它的 85%），之后只往天花板涨；线路干净 20 秒才把天花板上调 10% 试探一次
// - 统计窗口里包太少（静止画面、暂停中）不算数，免得没数据时一路往上涨
// 天花板在被控端进程里一直保留（同一条线路），新连接也从「起步码率和天花板里小的那个」开始
std::atomic<uint32_t> g_ceiling_kbps{0};  // 0 = 还没撞过

// 再看排队延迟。实机（玩三角洲）：码率涨到 100～120 Mbps 时 Tailscale 线路不丢包、
// 只排队，往返从 6 ms 涨到 100～240 ms，画面延迟跟着到一两百毫秒；只看丢包的老逻辑以为线路干净，还在往上加。
// 现在：连续两个统计窗口（约 1 秒）往返都比底数高出 25 ms 以上才算排队（单次抖动不算：本机测试时系统忙，单个 Ping
// 偶尔慢 20～30 ms）；高出 50 ms 以上 = 堵了，降到 60% 并记天花板；25～50 ms 降到 85% 且不再往上加
constexpr uint32_t kQueueBadUs = 50'000, kQueueWarnUs = 25'000;

void OnStats(const wire::StatsMsg& s, const wire::StatsDelayExt* d) {
  static int good_windows = 0;
  static uint64_t last_decrease_us = 0, last_bad_us = 0;
  const uint64_t now = NowUs();
  if (g_files && d && d->rtt_base_us && d->rtt_max_us > d->rtt_base_us)
    g_files->SetLinkQueue(d->rtt_max_us - d->rtt_base_us);  // 文件数据也按排队让路
  if (g.paused) return;
  uint32_t total = s.packets_received + s.packets_lost;
  if (total < 20) return;
  double loss = static_cast<double>(s.packets_lost) / total;
  uint32_t queue_us = 0;
  if (d && d->rtt_base_us && d->rtt_max_us > d->rtt_base_us) queue_us = d->rtt_max_us - d->rtt_base_us;
  uint32_t kbps = g.target_kbps.load();
  uint32_t nk = kbps;
  uint32_t ceil = g_ceiling_kbps.load();
  static int queue_windows = 0;
  queue_windows = queue_us >= kQueueWarnUs ? queue_windows + 1 : 0;
  if (queue_windows >= 2 && loss <= 0.02) {
    last_bad_us = now;
    good_windows = 0;
    if (now - last_decrease_us >= 1'000'000) {
      const bool bad = queue_us >= kQueueBadUs;
      const uint32_t c = std::max(opt.min_bitrate_kbps, static_cast<uint32_t>(kbps * 0.85));
      if (bad && (!ceil || c < ceil)) {
        ceil = c;
        g_ceiling_kbps = ceil;
      }
      nk = std::max(opt.min_bitrate_kbps, static_cast<uint32_t>(kbps * (bad ? 0.6 : 0.85)));
      last_decrease_us = now;
      if (nk != kbps)
        log::Media("线路排队 {} ms（往返 {} / 底数 {} ms）：码率 {} → {} kbps，天花板 {} kbps", queue_us / 1000,
                   d->rtt_max_us / 1000, d->rtt_base_us / 1000, kbps, nk, g_ceiling_kbps.load());
      g.target_kbps = nk;
      return;
    }
    return;
  }
  if (loss > 0.02) {
    last_bad_us = now;
    good_windows = 0;
    if (now - last_decrease_us >= 1'000'000) {
      const uint32_t c = std::max(opt.min_bitrate_kbps, static_cast<uint32_t>(kbps * 0.85));
      if (!ceil || c < ceil || loss > 0.10) ceil = c;
      g_ceiling_kbps = ceil;
      nk = std::max(opt.min_bitrate_kbps, static_cast<uint32_t>(kbps * (loss > 0.10 ? 0.5 : 0.8)));
      last_decrease_us = now;
    }
  } else if (loss < 0.005 && queue_windows == 0) {  // 刚有一次排队迹象时先不往上加
    const uint32_t limit = ceil ? std::min(ceil, opt.bitrate_kbps) : opt.bitrate_kbps;
    if (++good_windows >= 2 && now - last_decrease_us >= 2'000'000) {
      good_windows = 0;
      if (kbps < limit) {
        nk = std::min(limit, static_cast<uint32_t>(kbps * 1.10) + 100);
      } else if (ceil && now - last_bad_us >= 20'000'000 && ceil < opt.bitrate_kbps) {
        g_ceiling_kbps = std::min(opt.bitrate_kbps, static_cast<uint32_t>(ceil * 1.10) + 100);  // 干净 20 秒：试着再往上
        last_bad_us = now;
      }
    }
  } else {
    good_windows = 0;
  }
  if (nk != kbps) {
    g.target_kbps = nk;
    log::Media("码率 {} → {} kbps（丢包 {:.2f}%，天花板 {} kbps）", kbps, nk, loss * 100, g_ceiling_kbps.load());
  }
}

// 发送限速跟着目标码率走（2.5 倍，至少 10 Mbps，不超过 --pace）：关键帧摊开发，不在一瞬间倒进小水管
uint64_t PaceFor(uint32_t kbps) {
  if (opt.pace_mbps == 0) return 0;
  const uint64_t want = std::max<uint64_t>(10'000'000, static_cast<uint64_t>(kbps) * 1000 * 5 / 2);
  return std::min<uint64_t>(want, opt.pace_mbps * 1'000'000);
}

// 显示器增减后 DXGI 编号会变：按设备名重新对上
void ResolveDisplayByName() {
  if (opt.display_name.empty()) return;
  for (const auto& d : EnumerateDisplays())
    if (d.device_name == opt.display_name && d.index != opt.display) {
      log::Info("显示器编号变了：{} 现在是 {}（原来 {}）", log::Narrow(d.device_name), d.index, opt.display);
      opt.display = d.index;
    }
}

// ---------------- 采集编码线程 ----------------
void CaptureLoop(UdpSocket* sock, VideoSender* sender) {
  BoostThread();  // 游戏占满 CPU 时采集编码也要按时跑
  log::Info("GPU 调度优先级：{}", BoostGpuScheduling() ? "高（游戏占满显卡时采集编码不排队）" : "未能提高（非系统服务权限）");
  // 采集设备的 GPU 线程优先级（0～7）：同样是让桌面复制、编码在显卡忙时先跑
  auto boost_device = [](ID3D11Device* d) {
    IDXGIDevice* dx = nullptr;
    if (d && SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dx)))) {
      dx->SetGPUThreadPriority(7);
      dx->Release();
    }
  };
  std::unique_ptr<Capturer> cap;
  std::unique_ptr<Encoder> enc;
  const uint64_t interval_us = 1'000'000 / opt.fps;
  // 节流只防「超过帧率上限」，留 25% 余量：显示器刷新本身有抖动，卡死在整 1/fps 会把稍早到的帧
  // 推迟或丢掉（实机：60 Hz 屏只发出 45～53 fps）。计时从编码开始算，不含编码耗时
  const uint64_t min_gap_us = interval_us * 3 / 4;
  uint64_t last_encode_us = 0;
  bool dirty = false;
  bool have_frame = false;
  // 静止补清晰：画面变化后再用同一帧编码约 1 秒（半帧率），把首帧/大变化帧被码率压糊的部分补清楚。
  // 否则 DDA 在画面不动时不出新帧，糊的画面会一直留在控制端（实机反馈「清晰度低」）
  const int refine_frames = std::max(1, opt.fps / 2);
  int refine_left = 0;
  ID3D11Texture2D* last_tex = nullptr;
  uint64_t last_ts = 0;
  uint32_t applied_kbps = 0;
  std::vector<uint8_t> bits;
  uint64_t stat_t0 = NowUs();
  uint32_t stat_frames = 0, stat_keys = 0;
  uint64_t stat_bytes = 0, stat_enc_us = 0;
  uint64_t last_idr_us = 0;       // 关键帧限频：1 秒最多一个（丢包时控制端会连着要）
  uint64_t last_dda_retry_us = 0; // 掉到 GDI 兜底后定期试着切回 DDA

  uint64_t last_desk_check = 0;
  uint64_t last_ok_us = NowUs(), last_topo_check_us = 0;  // 最近一次采到新画面；最近一次查显示器布局
  while (!g.quit) {
    // 登录界面 / 锁屏 / UAC 弹窗在 Winlogon 桌面上：跟过去并重建采集器（只有系统服务方式才切得过去）
    if (NowUs() - last_desk_check >= 300'000) {
      last_desk_check = NowUs();
      std::wstring dn;
      if (FollowInputDesktop(&dn)) {
        log::Info("输入桌面切换到「{}」，重建采集", log::Narrow(dn));
        cap.reset();
        enc.reset();
        have_frame = false;
        dirty = false;
        g.want_key = true;
      }
    }
    if (cap && !opt.gdi && std::strcmp(cap->Name(), "GDI") == 0 && NowUs() - last_dda_retry_us >= 10'000'000) {
      // 实机：DDA 一次失效（0x80004005）后就一直停在 GDI，画质和帧率都差
      last_dda_retry_us = NowUs();
      auto c = CreateCapturer(opt.display, false);
      if (c && std::strcmp(c->Name(), "GDI") != 0) {
        log::Info("已从 GDI 兜底切回 {}", c->Name());
        cap = std::move(c);
        boost_device(cap->device());
        enc.reset();
        have_frame = false;
        dirty = false;
        g.want_key = true;
        continue;
      }
    }
    if (g.refresh_cap.exchange(false) && cap && !g.rebuild_cap) {
      if (cap->Refresh()) {
        dirty = false;
        have_frame = false;  // 等新复制对象给的第一张画面
      } else {
        g.rebuild_cap = true;
      }
    }
    if (g.rebuild_cap.exchange(false) && cap) {
      log::Info("新连接 / 显示器变了：重建采集器，先送一张当前画面");
      cap.reset();
      enc.reset();
      have_frame = false;
      dirty = false;
    }
    // 正在看却很久没有新画面：显示器布局变了（加 / 删虚拟屏、改分辨率）后，旧的桌面复制对象可能不报失效、
    // 只是再也不出帧。每 3 秒查一次这一路对应的显示器还在不在、位置有没有变，变了就重建
    if (cap && g.streaming && !g.paused && NowUs() - last_ok_us > 3'000'000 && NowUs() - last_topo_check_us > 3'000'000) {
      last_topo_check_us = NowUs();
      ResolveDisplayByName();
      if (!StillCurrent(*cap, opt.display)) {
        log::Warn("这一路的显示器布局变了（3 秒没有新画面），重建采集器");
        cap.reset();
        enc.reset();
        have_frame = false;
        dirty = false;
        g.want_key = true;
      }
    }
    if (!cap) {
      ResolveDisplayByName();
      cap = CreateCapturer(opt.display, opt.gdi);
      if (!cap) {
        Sleep(500);
        continue;
      }
      boost_device(cap->device());
      enc.reset();
      have_frame = false;
      g.want_key = true;
    }
    if (!g.streaming || g.paused) {
      // 没人连（或控制端没在看这一路）时也要定期取帧，否则 DDA 会积压；取到就丢。
      // DDA 等 30 ms（原 100 ms），切回这个标签时少等一点（GDI 每次都整屏截，仍按 100 ms）
      CapturedFrame f;
      CaptureResult ir = cap->Acquire(opt.gdi ? 100 : 30, &f);
      if (ir == CaptureResult::Lost) cap.reset();
      if (ir == CaptureResult::Ok) {  // 记住尺寸，HelloAck 要用
        g.width = f.width;
        g.height = f.height;
        last_tex = f.texture;
        last_ts = f.ts_us;
        have_frame = true;
        enc.reset();
      }
      continue;
    }

    uint64_t now = NowUs();
    uint64_t due = last_encode_us + min_gap_us;
    int wait_ms = now >= due ? 0 : static_cast<int>((due - now + 999) / 1000);
    if (dirty && now >= due) wait_ms = 0;  // 手上有新帧且已到时间：不等，直接编
    else if (dirty || !have_frame || refine_left > 0) wait_ms = std::max(wait_ms, 1);
    else wait_ms = std::max(wait_ms, 16);
    CapturedFrame f;
    CaptureResult r = cap->Acquire(wait_ms, &f);
    if (r == CaptureResult::Lost || r == CaptureResult::Error) {
      log::Warn("采集失效，重建采集器");
      cap.reset();
      Sleep(200);
      continue;
    }
    if (r == CaptureResult::Ok) {
      last_ok_us = NowUs();
      dirty = true;
      have_frame = true;
      last_tex = f.texture;
      last_ts = f.ts_us;
      if (g.width != static_cast<uint32_t>(f.width) || g.height != static_cast<uint32_t>(f.height)) {
        g.width = f.width;
        g.height = f.height;
        enc.reset();
      }
    }
    bool want_key = g.want_key.load();
    now = NowUs();
    if (want_key && enc && now - last_idr_us < 1'000'000) want_key = false;  // 先欠着，1 秒后再出关键帧
    if (!have_frame || now < last_encode_us + min_gap_us) continue;
    const bool refining = !dirty && !want_key && refine_left > 0;
    if (!dirty && !want_key && !refining) continue;
    if (refining && now < last_encode_us + interval_us * 2) continue;  // 补清晰用半帧率

    if (!enc) {
      EncodeParams p{static_cast<int>(g.width.load()) & ~1, static_cast<int>(g.height.load()) & ~1, opt.fps,
                     g.target_kbps.load()};
      enc = CreateEncoder(opt.encoder, cap->device(), cap->context(), cap->adapter(), p);
      if (!enc) {
        // 常见：没有 NVIDIA 显卡、程序文件夹里又没放 OpenH264。告诉控制端（不然那边只看到黑屏），每 3 秒说一次
        static uint64_t last_err_us = 0;
        static uint32_t err_seq = 1;
        const uint64_t t = NowUs();
        if (t - last_err_us > 3'000'000) {
          last_err_us = t;
          log::Error("没有可用的编码器（没有 NVIDIA 显卡时要把 openh264-2.4.1-win64.dll 放进程序文件夹）");
          PacketWriter pw(wire::MsgType::Error, err_seq++, t);
          pw.Put(wire::ErrorMsg{wire::ErrorCode::EncoderFailed});
          SendSealed(sock, pw.data(), pw.size());
        }
        Sleep(1000);
        continue;
      }
      g.encoder_kind = static_cast<uint8_t>(enc->kind());
      sender->SetEncoderKind(g.encoder_kind);
      applied_kbps = p.bitrate_kbps;
      sender->SetPacingRate(PaceFor(applied_kbps));
      want_key = true;
    }
    uint32_t tk = g.target_kbps.load();
    if (tk != applied_kbps) {
      enc->SetBitrate(tk);
      applied_kbps = tk;
      sender->SetPacingRate(PaceFor(tk));
    }
    if (want_key) g.want_key = false;
    bool is_key = false;
    uint64_t t0 = NowUs();
    if (!enc->Encode(last_tex, want_key, &bits, &is_key)) {
      log::Error("编码失败，重建编码器");
      enc.reset();
      continue;
    }
    uint64_t t1 = NowUs();
    last_encode_us = t0;
    if (is_key) last_idr_us = t0;
    if (refining) --refine_left;
    else refine_left = refine_frames;
    dirty = false;
    if (bits.empty()) continue;  // 编码器跳帧
    sender->SendFrame(bits.data(), bits.size(), is_key, last_ts, static_cast<uint16_t>(g.width.load()),
                      static_cast<uint16_t>(g.height.load()));
    stat_frames++;
    stat_keys += is_key ? 1 : 0;
    stat_bytes += bits.size();
    stat_enc_us += t1 - t0;
    if (t1 - stat_t0 >= 5'000'000) {
      double sec = (t1 - stat_t0) / 1e6;
      auto ss = sender->stats();
      log::Media("发送 {:.1f} fps {:.2f} Mbps 关键帧 {} 编码均值 {:.2f} ms 重传累计 {} 目标 {} kbps", stat_frames / sec,
                 stat_bytes * 8 / sec / 1e6, stat_keys, stat_frames ? stat_enc_us / 1000.0 / stat_frames : 0,
                 ss.resent, applied_kbps);
      stat_t0 = t1;
      stat_frames = stat_keys = 0;
      stat_bytes = stat_enc_us = 0;
    }
  }
  (void)sock;
}

// 前台程序是否「抓住」了光标：锁住光标（ClipCursor），或隐藏光标且窗口盖满被采集屏幕（全屏游戏）。
// 这时绝对坐标没意义，控制端要改发相对位移（游戏模式）
// 被控端自己加的光标锁定（游戏模式时把光标锁在本屏，见 RecvLoop）。判断「游戏有没有锁光标」时要排除它，
// 否则自己锁了自己就永远退不出游戏模式
bool g_own_clip = false;
RECT g_own_clip_rect{};
InputSeqFilter g_in_seq;  // 按键 / 按钮去重、丢掉迟到的（只在接收线程用，新连接清零）
uint32_t g_in_dups = 0;   // 诊断：重发被丢掉的条数（每 5 秒随输入统计一起记）

bool ClipIsFull(const RECT& clip) {
  const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  return clip.right - clip.left >= vw && clip.bottom - clip.top >= vh;
}

bool CursorCaptured(const RECT& screen) {
  RECT clip{};
  if (GetClipCursor(&clip) && !ClipIsFull(clip) && !(g_own_clip && EqualRect(&clip, &g_own_clip_rect))) return true;
  CURSORINFO ci{sizeof(ci)};
  if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING)) return false;
  HWND fg = GetForegroundWindow();
  RECT wr{};
  if (!fg || !GetWindowRect(fg, &wr)) return false;
  return wr.left <= screen.left && wr.top <= screen.top && wr.right >= screen.right && wr.bottom >= screen.bottom;
}

bool ForegroundIsVmware() {
  HWND fg = GetForegroundWindow();
  DWORD pid = 0;
  if (!fg || !GetWindowThreadProcessId(fg, &pid) || !pid) return false;
  bool yes = false;
  if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, path, &len)) {
      std::wstring exe(path, len);
      exe = exe.substr(exe.find_last_of(L'\\') + 1);
      for (auto& c : exe) c = static_cast<wchar_t>(towlower(c));
      yes = exe.rfind(L"vmware", 0) == 0 || exe.rfind(L"vmplayer", 0) == 0;
    }
    CloseHandle(p);
  }
  return yes;
}

// 当前光标是哪种系统标准光标。系统光标是共享资源，各程序 LoadCursor(nullptr, IDC_*) 拿到的是同一个句柄，
// 所以和 GetCursorInfo 的句柄直接比；程序自定义的光标比不上，当普通箭头
wire::CursorKind CurrentCursorKind() {
  struct Entry {
    LPCWSTR id;
    wire::CursorKind kind;
  };
  static const Entry kTable[] = {
      {IDC_IBEAM, wire::CursorKind::IBeam},       {IDC_WAIT, wire::CursorKind::Wait},
      {IDC_CROSS, wire::CursorKind::Cross},       {IDC_HAND, wire::CursorKind::Hand},
      {IDC_SIZEWE, wire::CursorKind::SizeWE},     {IDC_SIZENS, wire::CursorKind::SizeNS},
      {IDC_SIZENWSE, wire::CursorKind::SizeNWSE}, {IDC_SIZENESW, wire::CursorKind::SizeNESW},
      {IDC_SIZEALL, wire::CursorKind::SizeAll},   {IDC_NO, wire::CursorKind::No},
      {IDC_APPSTARTING, wire::CursorKind::AppStarting}, {IDC_HELP, wire::CursorKind::Help},
      {IDC_UPARROW, wire::CursorKind::UpArrow},
  };
  static HCURSOR handles[std::size(kTable)] = {};
  static bool loaded = false;
  if (!loaded) {
    for (size_t i = 0; i < std::size(kTable); ++i) handles[i] = LoadCursorW(nullptr, kTable[i].id);
    loaded = true;
  }
  CURSORINFO ci{sizeof(ci)};
  if (!GetCursorInfo(&ci) || !ci.hCursor) return wire::CursorKind::Arrow;
  for (size_t i = 0; i < std::size(kTable); ++i)
    if (ci.hCursor == handles[i]) return kTable[i].kind;
  return wire::CursorKind::Arrow;
}

std::unique_ptr<ClipboardSync> g_clip;  // 只有主进程有

// ---------------- 分屏子进程 + 标签栏「+」加虚拟屏 ----------------
// 每块屏一个被控端进程，端口 = 第 1 块屏端口 + k。子进程挂在「关闭即全部结束」的作业对象上：关掉主进程，所有屏幕一起停
HANDLE g_job = nullptr;

HANDLE SpawnStreamChild(const DisplayInfo& d, int k) {
  const int display = d.index;
  if (!g_job) {
    g_job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
    jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (g_job) SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &jl, sizeof(jl));
  }
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  // 带上设备名，显示器增减后子进程按名字找回自己那块（编号可能变）
  std::wstring cmd = std::format(
      L"\"{}\" --child --display {} --display-name \"{}\" --port {} --bitrate {} --pace {} --encoder {} --no-clipboard", self,
      display, d.device_name, opt.port + k, opt.bitrate_kbps, opt.pace_mbps, std::wstring(opt.encoder.begin(), opt.encoder.end()));
  if (opt.fps) cmd += std::format(L" --fps {}", opt.fps);
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
                      &si, &pi)) {
    log::Error("分屏：启动显示器 {} 的子进程失败 {}", display, GetLastError());
    return nullptr;
  }
  if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  log::Info("分屏：第 {} 路 = 显示器 {}（{}），由子进程负责，端口 {}（日志见同目录 host-*-{}.log）", k + 1, display,
            log::Narrow(d.device_name), opt.port + k, pi.dwProcessId);
  return pi.hProcess;
}

// ---------------- 屏幕表----------------
// 以前只在启动时数一次显示器、开好子进程就不管了。被控端是系统服务、开机就启动：那时第二块屏可能还没认出来
// （显示器没唤醒、DP 屏关着、驱动还在加载），之后再接上也不会多开一路，控制端连上只有一块、「+」里也找不到。
// 现在主进程每 2 秒（以及每次被查找时）重新数一次：新接上的实体屏开一路，子进程退出了重新拉起，整张表发给控制端
struct StreamSlot {
  int k = 0;                 // 第几路，端口 = opt.port + k
  std::wstring device;       // 显示器设备名
  bool virt = false;         // 「+」或 --virtual 加的虚拟屏
  HANDLE proc = nullptr;     // 子进程（第 0 路是主进程自己，为空）
  uint64_t spawned_us = 0;
  RECT rect{};
  bool present = true;       // 显示器还在
};
std::mutex g_slots_mu;
std::vector<StreamSlot> g_slots;
std::atomic<uint32_t> g_slots_ver{1};  // 表变了就加一（RecvLoop 据此马上发 ScreenList）
uint64_t g_last_refresh_us = 0;
uint32_t g_list_sent_ver = 0;  // 只在收包线程里用：上次发给控制端的屏幕表版本
bool AddScreenBusy();

void UpdateStreamCountLocked() {
  int n = 0;
  for (auto& s : g_slots) n = std::max(n, s.k + 1);
  g_stream_count = std::max(n, 1);
}

int FreeSlotIndexLocked() {
  for (int k = 1; k < wire::kMaxScreens; ++k)
    if (std::none_of(g_slots.begin(), g_slots.end(), [&](const StreamSlot& s) { return s.k == k; })) return k;
  return -1;
}

bool SlotAlive(const StreamSlot& s) { return s.k == 0 || (s.proc && WaitForSingleObject(s.proc, 0) == WAIT_TIMEOUT); }

// 重新数显示器：新实体屏开一路、退出的子进程重新拉起。force = 不管上次什么时候查过
void RefreshStreams(bool force) {
  if (g_is_child || !opt.all_displays) return;
  std::lock_guard lk(g_slots_mu);
  const uint64_t now = NowUs();
  if (!force && now - g_last_refresh_us < 1'000'000) return;
  g_last_refresh_us = now;
  const auto displays = EnumerateDisplays();
  if (displays.empty()) return;  // 枚举不到（安全桌面等）：别乱动
  bool changed = false;
  for (auto& s : g_slots) {
    auto it = std::find_if(displays.begin(), displays.end(), [&](const DisplayInfo& d) { return d.device_name == s.device; });
    const bool present = it != displays.end();
    if (present != s.present) {
      s.present = present;
      changed = true;
      log::Info("屏幕表：第 {} 路的显示器 {} {}", s.k + 1, log::Narrow(s.device), present ? "又出现了" : "不见了");
    }
    if (present && !EqualRect(&s.rect, &it->desktop_rect)) {
      s.rect = it->desktop_rect;
      changed = true;
    }
    // 子进程没了（崩溃、被结束）而显示器还在：5 秒后重新拉起
    if (s.k > 0 && present && s.proc && WaitForSingleObject(s.proc, 0) == WAIT_OBJECT_0 && now - s.spawned_us > 5'000'000) {
      DWORD code = 0;
      GetExitCodeProcess(s.proc, &code);
      CloseHandle(s.proc);
      log::Warn("屏幕表：第 {} 路子进程退出了（退出码 {}），重新启动", s.k + 1, code);
      s.proc = SpawnStreamChild(*it, s.k);
      s.spawned_us = now;
      changed = true;
    }
  }
  // 新接上的显示器（「+」正在加虚拟屏时先不认，免得把它当成实体屏抢走）
  if (!AddScreenBusy()) {
    for (const auto& d : displays) {
      if (std::any_of(g_slots.begin(), g_slots.end(), [&](const StreamSlot& s) { return s.device == d.device_name; })) continue;
      const int k = FreeSlotIndexLocked();
      if (k < 0) break;
      log::Info("屏幕表：发现新显示器 {}（{}）[{},{} - {},{}]，开第 {} 路", d.index, log::Narrow(d.device_name),
                d.desktop_rect.left, d.desktop_rect.top, d.desktop_rect.right, d.desktop_rect.bottom, k + 1);
      StreamSlot s;
      s.k = k;
      s.device = d.device_name;
      s.rect = d.desktop_rect;
      s.proc = SpawnStreamChild(d, k);
      s.spawned_us = now;
      g_slots.push_back(s);
      changed = true;
    }
  }
  if (changed) {
    UpdateStreamCountLocked();
    ++g_slots_ver;
  }
}

std::vector<uint8_t> BuildScreenList() {
  std::lock_guard lk(g_slots_mu);
  std::vector<StreamSlot> v = g_slots;
  std::sort(v.begin(), v.end(), [](const StreamSlot& a, const StreamSlot& b) { return a.k < b.k; });
  if (v.size() > static_cast<size_t>(wire::kMaxScreens)) v.resize(wire::kMaxScreens);
  std::vector<uint8_t> b(sizeof(wire::ScreenListHdr) + v.size() * sizeof(wire::ScreenEntry));
  wire::ScreenListHdr h{static_cast<uint8_t>(v.size()), {}};
  std::memcpy(b.data(), &h, sizeof(h));
  for (size_t i = 0; i < v.size(); ++i) {
    wire::ScreenEntry e{};
    e.index = static_cast<uint8_t>(v[i].k);
    e.kind = v[i].virt ? wire::ScreenKind::Virtual : wire::ScreenKind::Physical;
    e.alive = SlotAlive(v[i]) && v[i].present ? 1 : 0;
    e.left = v[i].rect.left;
    e.top = v[i].rect.top;
    e.right = v[i].rect.right;
    e.bottom = v[i].rect.bottom;
    std::memcpy(b.data() + sizeof(h) + i * sizeof(e), &e, sizeof(e));
  }
  return b;
}

void ScreenWatchLoop() {
  while (!g.quit) {
    Sleep(2000);
    RefreshStreams(false);
  }
}

ParsecVdd& Vdd() {
  static ParsecVdd v;  // 活到进程结束，心跳一直发；进程退出后虚拟屏 1 秒内自动消失
  return v;
}
bool g_vdd_open = false;
std::mutex g_vdd_mu;  // 打开 / 安装驱动串行（启动时后台预装和「+」可能同时来）

// 打开虚拟屏驱动；没装就自动装，装完等系统把设备认出来（最多 20 秒）
bool EnsureVdd() {
  std::lock_guard lk(g_vdd_mu);
  if (g_vdd_open) return true;
  g_vdd_open = Vdd().Open();
  if (g_vdd_open || !InstallParsecVdd()) return g_vdd_open;
  for (int i = 0; i < 20 && !g_vdd_open; ++i) {
    Sleep(1000);
    g_vdd_open = Vdd().Open();
  }
  log::Info("虚拟屏驱动自动安装{}", g_vdd_open ? "成功，已连接" : "后仍然打不开（可能要重启电脑一次）");
  return g_vdd_open;
}

struct AddedScreen {
  int vdd_idx;
  HANDLE proc;
};
struct AddScreenState {
  std::mutex mu;
  bool busy = false;
  uint32_t last_id = 0;       // 最近一次请求（重发的同一个请求不再加一块）
  bool have_reply = false;    // last_id 的结果已出
  bool reply_pending = false; // 结果还没发给控制端
  wire::AddScreenReplyMsg reply{};
  std::vector<AddedScreen> added;
};
AddScreenState g_add;

void AddScreenWorker(wire::AddScreenMsg m) {
  wire::AddScreenReplyMsg r{m.request_id, wire::AddScreenStatus::Failed, 0, 0};
  AddedScreen as{-1, nullptr};
  EnsureVdd();
  if (!g_vdd_open) {
    r.status = wire::AddScreenStatus::NoDriver;
  } else {
    VirtualMode mode{std::clamp<int>(m.width, 640, 7680), std::clamp<int>(m.height, 480, 4320), std::clamp<int>(m.hz, 24, 240)};
    log::Info("「+」加虚拟屏：{}x{}@{}", mode.width, mode.height, mode.hz);
    const auto names = SetupVirtualDisplays(&Vdd(), {mode});
    as.vdd_idx = Vdd().last_added();
    if (!names.empty()) {
      const auto displays = EnumerateDisplays();
      auto it = std::find_if(displays.begin(), displays.end(), [&](const DisplayInfo& d) { return d.device_name == names[0]; });
      std::lock_guard lk(g_slots_mu);
      const int k = FreeSlotIndexLocked();
      if (it != displays.end() && k > 0 && (as.proc = SpawnStreamChild(*it, k))) {
        r.status = wire::AddScreenStatus::Ok;
        r.index = static_cast<uint8_t>(k);
        StreamSlot s;
        s.k = k;
        s.device = names[0];
        s.virt = true;
        s.proc = as.proc;
        s.spawned_us = NowUs();
        s.rect = it->desktop_rect;
        g_slots.push_back(s);
        UpdateStreamCountLocked();
        ++g_slots_ver;
        log::Info("「+」虚拟屏已加好：显示器 {}（{}），第 {} 路，端口 {}", it->index, log::Narrow(names[0]), k + 1, opt.port + k);
      }
    }
    if (r.status != wire::AddScreenStatus::Ok && as.vdd_idx >= 0) {
      Vdd().Remove(as.vdd_idx);  // 没用上就拔掉
      as.vdd_idx = -1;
    }
  }
  std::lock_guard lk(g_add.mu);
  if (r.status == wire::AddScreenStatus::Ok) g_add.added.push_back(as);
  g_add.busy = false;
  g_add.reply = r;
  g_add.have_reply = g_add.reply_pending = true;
}

// 收到「+」：同一个请求号重发时只补发结果；正在加时回「忙」
void OnAddScreen(const wire::AddScreenMsg& m) {
  bool full;  // 先查空位再拿 g_add.mu（RefreshStreams 是先拿 g_slots_mu 再问忙不忙，锁顺序不能反）
  {
    std::lock_guard sl(g_slots_mu);
    full = FreeSlotIndexLocked() < 0;
  }
  std::lock_guard lk(g_add.mu);
  if (m.request_id == g_add.last_id) {
    if (g_add.have_reply) g_add.reply_pending = true;
    return;
  }
  wire::AddScreenStatus st = wire::AddScreenStatus::Ok;
  if (g_is_child) st = wire::AddScreenStatus::NotMain;
  else if (g_add.busy) st = wire::AddScreenStatus::Busy;
  else if (full) st = wire::AddScreenStatus::TooMany;
  if (st != wire::AddScreenStatus::Ok) {
    g_add.reply = {m.request_id, st, 0, 0};
    g_add.reply_pending = true;
    return;
  }
  g_add.busy = true;
  g_add.last_id = m.request_id;
  g_add.have_reply = false;
  std::thread(AddScreenWorker, m).detach();
}

bool AddScreenBusy() {
  std::lock_guard lk(g_add.mu);
  return g_add.busy;
}

void RemoveAddedScreens() {
  std::vector<AddedScreen> v;
  {
    std::lock_guard lk(g_add.mu);
    v.swap(g_add.added);
    g_add.last_id = 0;
    g_add.have_reply = g_add.reply_pending = false;
  }
  if (v.empty()) return;
  for (auto& a : v) {
    if (a.proc) {
      TerminateProcess(a.proc, 0);
      WaitForSingleObject(a.proc, 2000);
      std::lock_guard sl(g_slots_mu);
      g_slots.erase(std::remove_if(g_slots.begin(), g_slots.end(), [&](const StreamSlot& s) { return s.proc == a.proc; }),
                    g_slots.end());
      CloseHandle(a.proc);
    }
    Vdd().Remove(a.vdd_idx);
  }
  {
    std::lock_guard sl(g_slots_mu);
    UpdateStreamCountLocked();
    ++g_slots_ver;
  }
  log::Info("控制端断开：这次连接里加的 {} 块虚拟屏已拔掉", v.size());
}

// ---------------- 网络接收线程 ----------------
// ---- 从被控端拖文件出来----
// 左键按着拖动刚开始（离起点 12 像素），就在另一个线程里查「起点是不是资源管理器 / 桌面上选中的文件」；
// 控制端拖到远程窗口外面时发 DragOutReq，那时多半已经查好了。是文件：被控端这边按 Esc 取消拖动，
// 把那些文件作为一份 DragOut 清单发过去，控制端在本机接着拖（落在哪个文件夹就放哪）
struct DragOutState {
  std::mutex mu;
  std::condition_variable cv;
  uint32_t gen = 0;  // 查的是第几次按下（SendInputInjector::drag_gen）
  bool started = false, ready = false;
  std::vector<std::wstring> paths;
};
DragOutState g_dragout;

void StartDragQuery(uint32_t gen, POINT start) {
  {
    std::lock_guard lk(g_dragout.mu);
    if (g_dragout.started && g_dragout.gen == gen) return;
    g_dragout.gen = gen;
    g_dragout.started = true;
    g_dragout.ready = false;
    g_dragout.paths.clear();
  }
  std::thread([gen, start] {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<std::wstring> paths = DraggedFilesAt(start);
    if (SUCCEEDED(co)) CoUninitialize();
    std::lock_guard lk(g_dragout.mu);
    if (g_dragout.gen != gen) return;
    g_dragout.paths = std::move(paths);
    g_dragout.ready = true;
    g_dragout.cv.notify_all();
  }).detach();
}

// 控制端问「拖的是不是文件」：等查询结果（最多 6 秒），是文件就取消这边的拖动、发清单，再回复
void AnswerDragOut(UdpSocket* sock, uint32_t press, bool dragging, uint32_t gen) {
  std::thread([sock, press, dragging, gen] {
    wire::DragOutReplyMsg r{};
    r.press = press;
    r.result = wire::DragOutResult::NotFiles;
    std::vector<std::wstring> paths;
    if (dragging) {
      std::unique_lock lk(g_dragout.mu);
      g_dragout.cv.wait_for(lk, std::chrono::seconds(6), [gen] { return g_dragout.gen != gen || g_dragout.ready; });
      if (g_dragout.gen == gen && g_dragout.ready) paths = g_dragout.paths;
    }
    if (!paths.empty()) {
      FollowInputDesktop();  // 新线程：先到输入桌面上，按键才发得出去
      INPUT k[2]{};
      for (int i = 0; i < 2; ++i) {
        k[i].type = INPUT_KEYBOARD;
        k[i].ki.wVk = VK_ESCAPE;
        k[i].ki.wScan = 0x01;
        k[i].ki.dwFlags = i ? KEYEVENTF_KEYUP : 0;
      }
      SendInput(2, k, sizeof(INPUT));  // 被控端资源管理器里的拖动取消掉，免得松手时文件在那边被挪走
      std::wstring err;
      r.list_id = g_files ? g_files->Offer(paths, wire::FilePurpose::DragOut, 0, 0, &err) : 0;
      r.result = r.list_id ? wire::DragOutResult::Files : wire::DragOutResult::Failed;
      if (!r.list_id) log::Conn("拖出：清单没发成：{}", log::Narrow(err));
    }
    log::Conn("拖出：控制端拖到窗口外面了（第 {} 下）→ {}", press,
              r.result == wire::DragOutResult::Files ? std::format("是 {} 项文件，清单 #{}", paths.size(), r.list_id)
              : r.result == wire::DragOutResult::Failed ? std::string("是文件，但清单没发成")
                                                         : std::string(dragging ? "拖的不是文件" : "被控端这边没在拖"));
    static std::atomic<uint32_t> dseq{1};
    PacketWriter pw(wire::MsgType::DragOutReply, dseq++, NowUs());
    pw.Put(r);
    SendSealed(sock, pw.data(), pw.size());
  }).detach();
}

void RecvLoop(UdpSocket* sock, VideoSender* sender, SendInputInjector* injector) {
  BoostThread();  // 键鼠一到就注入
  std::vector<uint8_t> buf(64 * 1024);
  uint32_t seq = 1;
  // 明文回包：只用于握手、拒绝、查找（还没有加密通道的时候）
  auto reply = [&](const Endpoint& to, PacketWriter& pw) { sock->SendTo(to, pw.data(), pw.size()); };
  // 发给已连上的控制端：加密
  auto reply_peer = [&](PacketWriter& pw, bool lock_held = false) { SendSealed(sock, pw.data(), pw.size(), lock_held); };
  std::vector<uint8_t> plain;
  uint64_t last_public_log = 0;
  uint64_t last_input_log = NowUs();
  // 光标抓取状态：100 ms 采样一次，连续 300 ms 一致才算变化；变化时和每 2 秒发给控制端
  bool captured = false, raw_last = false;
  uint64_t raw_since = 0, last_cursor_check = 0, last_cursor_send = 0;
  uint64_t last_shape_check = 0, last_shape_send = 0;
  wire::CursorKind last_shape = wire::CursorKind::Arrow;

  uint64_t last_desk_check = 0, last_panel = 0, last_rect_check = 0;
  uint32_t drag_queried_gen = 0;  // 这一下按下已经开始查「拖的是不是文件」了
  while (!g.quit) {
    Endpoint from;
    int n = sock->RecvFrom(buf.data(), buf.size(), &from, 20);  // 20 ms：光标形状要跟得上
    uint64_t now = NowUs();
    if (now - last_desk_check >= 200'000) {  // 注入也要在输入桌面上（登录界面、UAC）
      last_desk_check = now;
      std::wstring dn;
      if (FollowInputDesktop(&dn)) log::Conn("键鼠注入切到桌面「{}」", log::Narrow(dn));
    }
    // 点击落点跟着显示器现在的位置走。以前只在启动时定一次：用户那台以系统服务开机时
    // 只看到 DISPLAY1 在 (0,0)，登录后 Windows 把 DISPLAY2 排到 (0,0)、DISPLAY1 挪到 (0,1080)；画面按名字跟了过去，
    // 点击却还往 (0,0) 那块注入——「点屏幕 2 实际点到屏幕 1」
    if (now - last_rect_check >= 1'000'000 && !opt.display_name.empty()) {
      last_rect_check = now;
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      if (EnumDisplaySettingsExW(opt.display_name.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) && dm.dmPelsWidth > 0 &&
          dm.dmPelsHeight > 0) {
        const RECT r{dm.dmPosition.x, dm.dmPosition.y, dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth),
                     dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight)};
        const RECT& old = injector->target();
        if (!EqualRect(&r, &old)) {
          log::Conn("{} 的位置变了：[{},{} - {},{}] → [{},{} - {},{}]，点击跟着换过去", log::Narrow(opt.display_name), old.left,
                    old.top, old.right, old.bottom, r.left, r.top, r.right, r.bottom);
          injector->SetTargetRect(r);
        }
      }
    }
    if (now - last_input_log >= 5'000'000) {  // 每 5 秒记一次收到的输入（排查「点不了」）
      auto c = injector->TakeCounts();
      if (c.keys + c.moves + c.rel_moves + c.buttons + c.wheels + c.failed)
        log::Conn("5 秒内注入：按键 {} 鼠标移动 {} 相对移动 {} 鼠标按钮 {} 滚轮 {} 失败 {}（重发去掉 {}）", c.keys, c.moves,
                  c.rel_moves, c.buttons, c.wheels, c.failed, g_in_dups);
      g_in_dups = 0;
      last_input_log = now;
      // 诊断：左键连着两次检查都是按下的 → 记下谁抓着鼠标、光标锁在哪（查「传文件时别的屏点不动」用）
      static bool left_was_down = false;
      static int stuck_logs = 0;
      const bool left_down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
      if (left_down && left_was_down && stuck_logs < 20) {
        ++stuck_logs;
        GUITHREADINFO gi{sizeof(gi)};
        HWND fg = GetForegroundWindow();
        GetGUIThreadInfo(fg ? GetWindowThreadProcessId(fg, nullptr) : 0, &gi);
        wchar_t cap_cls[64] = L"-", fg_cls[64] = L"-";
        if (gi.hwndCapture) GetClassNameW(gi.hwndCapture, cap_cls, 64);
        if (fg) GetClassNameW(fg, fg_cls, 64);
        RECT clip{};
        GetClipCursor(&clip);
        log::Conn("诊断：被控端左键已按住超过 5 秒（前台 {}，抓鼠标的窗口 {}，光标范围 ({},{})-({},{})，本进程按着 {} 个按钮{}）",
                  log::Narrow(fg_cls), log::Narrow(cap_cls), clip.left, clip.top, clip.right, clip.bottom,
                  injector->held_buttons(), g.paused ? "，本路已暂停" : "");
      }
      // 保险：这一路已暂停却还按着按钮（比如暂停先到、松开晚到又被当成过期丢掉）→ 松开
      if (g.paused && injector->held_buttons()) {
        log::Conn("保险：这一路已暂停却还按着 {} 个鼠标按钮，松开", injector->held_buttons());
        injector->ReleaseAll();
      }
      left_was_down = left_down;
    }
    if (now - last_cursor_check >= 100'000) {
      last_cursor_check = now;
      // VMware 抓鼠标不锁光标也不一定隐藏，单靠 CursorCaptured 看不出来，用注入器的推断补上
      const bool vm_fg = injector->vm_grab_hint() && ForegroundIsVmware();
      if (injector->vm_grab_hint() && !vm_fg) injector->ClearVmGrabHint();
      const bool raw = CursorCaptured(injector->target()) || vm_fg;
      // 诊断：VMware 在前台时记下它对光标做了什么（隐藏？锁住？），状态变了才记，最多 60 条。
      // 虚拟机里远程鼠标乱跑、方向不对时，靠这几行日志确认是不是没装 VMware Tools
      {
        static int vm_state = -1, vm_logs = 0;
        int st = -1;
        if (ForegroundIsVmware()) {
          CURSORINFO ci{sizeof(ci)};
          const bool showing = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
          RECT clip{};
          const bool clipped = GetClipCursor(&clip) && !ClipIsFull(clip) && !(g_own_clip && EqualRect(&clip, &g_own_clip_rect));
          st = (showing ? 1 : 0) | (clipped ? 2 : 0);
          if (st != vm_state && vm_logs < 60) {
            ++vm_logs;
            POINT cp{};
            GetCursorPos(&cp);
            log::Conn("VMware 在前台：光标{}、{}（光标 ({},{}) 锁定范围 ({},{})-({},{})）", showing ? "显示" : "隐藏",
                      clipped ? "被锁住（抓住了鼠标）" : "没锁", cp.x, cp.y, clip.left, clip.top, clip.right, clip.bottom);
          }
        }
        vm_state = st;
      }
      if (raw != raw_last) {
        raw_last = raw;
        raw_since = now;
      }
      bool changed = false;
      if (raw != captured && now - raw_since >= 300'000) {
        captured = raw;
        changed = true;
        injector->SetCaptured(captured);
        log::Conn("光标{}（{}）", captured ? "被前台程序抓住" : "已释放",
                  captured ? "游戏模式：控制端改发相对位移" : "桌面模式：绝对坐标");
      }
      // 游戏模式下把光标锁在本屏：有的游戏只隐藏光标、不锁光标，靠原始输入读鼠标。远程发来的相对位移会让
      // 真实光标一路漂到屏幕外（另一块屏），这时一点鼠标就点到了游戏外面的东西
      //（左右甩鼠标会飞出屏幕）。本机玩时游戏全屏占着这块屏，所以这里锁到本屏
      {
        RECT clip{};
        const bool have_clip = GetClipCursor(&clip) != FALSE;
        const RECT tgt = injector->target();
        bool has_peer;
        {
          std::lock_guard lk(g.mu);
          has_peer = g.peer.valid;
        }
        g_cursor.Tick(captured || vm_fg, has_peer);  // 游戏模式 / 断开 / 5 秒没动：把被控端指针换回来
        if (captured && !vm_fg && has_peer && tgt.right > tgt.left) {
          // 没有任何锁定（或者 Windows 切前台时把我们的锁定清了）→ 锁上；游戏自己锁了更小的范围就不动它
          if (have_clip && ClipIsFull(clip)) {
            ClipCursor(&tgt);
            if (!g_own_clip) log::Conn("游戏模式：被控端光标已锁在本屏 ({},{})-({},{})", tgt.left, tgt.top, tgt.right, tgt.bottom);
            g_own_clip = true;
            g_own_clip_rect = tgt;
          }
        } else if (g_own_clip) {
          if (have_clip && EqualRect(&clip, &g_own_clip_rect)) ClipCursor(nullptr);
          g_own_clip = false;
          log::Conn("游戏模式结束：已解除被控端光标锁定");
        }
      }
      Endpoint peer;
      {
        std::lock_guard lk(g.mu);
        peer = g.peer;
      }
      if (peer.valid && (changed || now - last_cursor_send >= 2'000'000)) {
        PacketWriter pw(wire::MsgType::CursorState, seq++, now);
        pw.Put(wire::CursorStateMsg{static_cast<uint8_t>(captured ? 1 : 0), {}});
        reply_peer(pw);
        last_cursor_send = now;
      }
    }
    // 光标形状：约 20 ms 查一次，变了马上发、平时每秒补发一次。控制端据此显示双向箭头、I 字形等
    // （不然窗口边缘缩放不了：看不见缩放光标，找不到那条几像素宽的边）
    if (now - last_shape_check >= 20'000) {
      last_shape_check = now;
      const wire::CursorKind k = CurrentCursorKind();
      Endpoint peer;
      {
        std::lock_guard lk(g.mu);
        peer = g.peer;
      }
      if (peer.valid && (k != last_shape || now - last_shape_send >= 1'000'000)) {
        PacketWriter pw(wire::MsgType::CursorShape, seq++, now);
        pw.Put(wire::CursorShapeMsg{k, {}});
        reply_peer(pw);
        last_shape = k;
        last_shape_send = now;
      }
    }
    {
      std::lock_guard lk(g.mu);
      if (g.peer.valid && now - g.peer_heard_us > kPeerTimeoutUs) {
        log::Conn("控制端 {} 超时断开", g.peer.ToString());
        DropPeerLocked();
        if (g_clip) g_clip->SetActive(false);
        injector->ReleaseAll();
      }
    }
    if (g_kick.exchange(false)) {  // 被控端侧边栏点了「断开」
      std::lock_guard lk(g.mu);
      if (g.peer.valid) {
        log::Conn("被控端这边点了「断开」：断开控制端 {}，10 秒内它再连直接拒绝", g.peer.ToString());
        for (int i = 0; i < 3; ++i) {  // 加密发，丢一两个也能收到
          PacketWriter pw(wire::MsgType::Error, seq++, now);
          pw.Put(wire::ErrorMsg{wire::ErrorCode::Kicked});
          reply_peer(pw, true);
        }
        g_kick_ip = g.peer.addr.sin_addr.s_addr;
        g_kick_until = now + 10'000'000;
        DropPeerLocked();
        if (g_clip) g_clip->SetActive(false);
        injector->ReleaseAll();
      }
    }
    if (!g_is_child && now - last_panel >= 500'000) {  // 被控端侧边栏：半秒更新一次
      last_panel = now;
      PanelState ps;
      {
        std::lock_guard lk(g.mu);
        ps.connected = g.peer.valid;
        if (ps.connected) {
          const std::string p = g.peer.ToString();
          ps.peer.assign(p.begin(), p.end());
          if (const size_t c = ps.peer.rfind(L':'); c != std::wstring::npos) ps.peer.resize(c);  // 只要 IP，不要端口
          ps.since_us = g_peer_since;
        }
      }
      if (ps.connected && g_files) {
        const FileService::Progress fp = g_files->progress();
        ps.files = PanelFilesLine(fp, &ps.files_frac);
        if (!ps.files.empty()) ps.files_id = fp.list_id;  // 新的一份 = 侧边栏自动展开
      }
      PanelUpdate(ps);
    }
    {  // 「+」加虚拟屏的结果（后台线程做完后在这里发给控制端）
      wire::AddScreenReplyMsg ar{};
      bool send = false;
      {
        std::lock_guard lk(g_add.mu);
        if (g_add.reply_pending) {
          g_add.reply_pending = false;
          ar = g_add.reply;
          send = true;
        }
      }
      if (send) {
        PacketWriter pw(wire::MsgType::AddScreenReply, seq++, now);
        pw.Put(ar);
        reply_peer(pw);
      }
    }
    {  // 屏幕表：变了马上发，平时每 3 秒补发一次（丢了也能补上）。只有主进程发
      static uint64_t last_list_send = 0;
      bool has_peer;
      {
        std::lock_guard lk(g.mu);
        has_peer = g.peer.valid;
      }
      const uint32_t ver = g_slots_ver.load();
      if (!g_is_child && has_peer && (ver != g_list_sent_ver || now - last_list_send >= 3000000)) {
        const auto body_bytes = BuildScreenList();
        PacketWriter pw(wire::MsgType::ScreenList, seq++, now);
        pw.Append(body_bytes.data(), body_bytes.size());
        reply_peer(pw);
        if (ver != g_list_sent_ver) log::Conn("屏幕表发给控制端：{} 路", body_bytes.empty() ? 0 : body_bytes[0]);
        g_list_sent_ver = ver;
        last_list_send = now;
      }
    }
    if (n <= 0 || !wire::ValidHeader(buf.data(), n)) continue;
    // 加密包：只有当前控制端的、解得开的才收。解开后按里面的原始包处理
    const uint8_t* pkt = buf.data();
    size_t plen = static_cast<size_t>(n);
    bool is_peer = false;
    if (sec::IsSecurePacket(buf.data(), n)) {
      std::shared_ptr<sec::Channel> ch;
      {
        std::lock_guard lk(g.mu);
        if (g.peer.valid && g.peer == from) ch = g.chan;
      }
      if (!ch || !ch->Open(buf.data(), n, &plain) || !wire::ValidHeader(plain.data(), plain.size())) continue;
      pkt = plain.data();
      plen = plain.size();
      is_peer = true;
      std::lock_guard lk(g.mu);
      g.peer_heard_us = now;
    }
    auto* h = reinterpret_cast<const wire::Header*>(pkt);
    const uint8_t* body = pkt + sizeof(wire::Header);
    size_t blen = plen - sizeof(wire::Header);

    // 明文只接受查找和 Hello；设了 only_local=1 时只理局域网 / 本机 / 组网工具网段里的地址
    if (!is_peer && g_only_local && (g_test_all_public || !SameNetwork(from.addr.sin_addr.s_addr))) {
      if (h->type == wire::MsgType::Hello) {
        if (now - last_public_log > 10'000'000) {
          log::Warn("拒绝外网地址 {} 的连接（host.ini 里设了 only_local=1，它不在局域网、也不在本机任何一块网卡的网段里）",
                    from.ToString());
          last_public_log = now;
        }
        PacketWriter pw(wire::MsgType::Error, seq++, now);
        pw.Put(wire::ErrorMsg{wire::ErrorCode::NotAllowed});
        reply(from, pw);
      }
      continue;
    }

    if (h->type == wire::MsgType::Discover) {  // 查找设备码：不管有没有人在连都回
      if (blen >= sizeof(wire::DiscoverMsg)) {
        const uint32_t want = reinterpret_cast<const wire::DiscoverMsg*>(body)->device_id;
        if (want == 0 || want == g_creds.id) {
          RefreshStreams(false);  // 被查找时先数一遍显示器，刚接上的屏也算进去
          wire::DiscoverReplyMsg r{};
          r.device_id = g_creds.id;
          r.port = opt.port;
          r.screens = static_cast<uint8_t>(g_stream_count);
          r.host_build = kBuild;
          DWORD nlen = 32;
          GetComputerNameW(r.name, &nlen);
          PacketWriter pw(wire::MsgType::DiscoverReply, seq++, now);
          pw.Put(r);
          reply(from, pw);
        }
      }
      continue;
    }
    if (h->type == wire::MsgType::Hello) {
      if (is_peer || blen < sizeof(wire::HelloMsg)) continue;  // Hello 只走明文
      if (now < g_kick_until && from.addr.sin_addr.s_addr == g_kick_ip) {  // 刚被这边「断开」的控制端：不让它自动连回来
        PacketWriter pw(wire::MsgType::Error, seq++, now);
        pw.Put(wire::ErrorMsg{wire::ErrorCode::Kicked});
        reply(from, pw);
        continue;
      }
      const uint8_t* extra = body + sizeof(wire::HelloMsg);
      const size_t extra_len = blen - sizeof(wire::HelloMsg);
      wire::HelloMsg hm;
      std::memcpy(&hm, body, sizeof(hm));
      std::lock_guard lk(g.mu);
      auto send_ack = [&] {
        PacketWriter pw(wire::MsgType::HelloAck, seq++, now);
        wire::HelloAckMsg ack{};
        ack.width = static_cast<uint16_t>(g.width.load());
        ack.height = static_cast<uint16_t>(g.height.load());
        ack.fps = static_cast<uint16_t>(opt.fps);
        ack.codec = wire::Codec::H264;
        ack.encoder_kind = g.encoder_kind.load();
        ack.bitrate_kbps = g.target_kbps.load();
        const RECT& sr = injector->target();
        ack.screen_left = sr.left;
        ack.screen_top = sr.top;
        ack.screen_right = sr.right;
        ack.screen_bottom = sr.bottom;
        pw.Put(ack);
        // 告诉控制端我会传文件；42：认输入序号（旧控制端按长度忽略）
        pw.Put(wire::HelloAckExt{kBuild, static_cast<uint16_t>(wire::kHostFlagFiles | wire::kHostFlagInputSeq | wire::kHostFlagDragOut), 0});
        reply_peer(pw, true);  // 加密发：控制端解得开，才说明被控端也知道密码
      };
      if (g.peer.valid && g.peer == from) {
        // 已连上的控制端没收到 HelloAck、重发了同一个 Hello：会话号和确认值都对得上才补发，其他一律不理
        // （明文 Hello 谁都能伪造来源地址，不能让它改连接状态）
        if (extra_len >= sizeof(wire::HelloAuth2)) {
          wire::HelloAuth2 ha;
          std::memcpy(&ha, extra, sizeof(ha));
          sec::Key32 cf;
          std::memcpy(cf.data(), ha.confirm, cf.size());
          if (std::memcmp(ha.sid, g.sid.data(), g.sid.size()) == 0 && sec::ConstantTimeEqual(cf, g.confirm)) send_ack();
        }
        continue;
      }
      wire::SecureChallengeMsg chal{};
      sec::SessionKeys keys;
      sec::Sid sid{};
      const AuthResult ar = CheckHelloAuth(from, body, extra, extra_len, now, &chal, &keys, &sid);
      if (ar == AuthResult::Challenge) {
        PacketWriter pw(wire::MsgType::SecureChallenge, seq++, now);
        pw.Put(chal);
        reply(from, pw);
        continue;
      }
      if (ar != AuthResult::Ok) {
        static uint64_t last_old_log = 0;  // 旧控制端每 0.5 秒重发一次 Hello，日志 10 秒记一条
        if (ar == AuthResult::Old && now - last_old_log > 10'000'000 && (last_old_log = now))
          log::Conn("拒绝 {}：控制端内部版本 {}，太旧，不支持加密连接（需要 28 及以上）", from.ToString(), hm.client_build);
        PacketWriter pw(wire::MsgType::Error, seq++, now);
        pw.Put(wire::ErrorMsg{ar == AuthResult::Locked ? wire::ErrorCode::AuthLocked
                              : ar == AuthResult::Old  ? wire::ErrorCode::NeedUpgrade
                                                       : wire::ErrorCode::AuthFailed});
        reply(from, pw);
        continue;
      }
      if (g.peer.valid) {
        PacketWriter pw(wire::MsgType::Error, seq++, now);
        pw.Put(wire::ErrorMsg{wire::ErrorCode::Busy});
        reply(from, pw);
        log::Conn("拒绝 {}：已有控制端 {}", from.ToString(), g.peer.ToString());
        continue;
      }
      log::Conn("控制端连接: {}（连接密码正确，已加密）", from.ToString());
      {
        const uint32_t c = g_ceiling_kbps.load();  // 每次新连接从起步码率（撞过天花板就取天花板）开始探
        g.target_kbps = std::min({opt.start_bitrate_kbps, opt.bitrate_kbps, c ? c : opt.bitrate_kbps});
      }
      g.paused = false;
      g.peer = from;
      g.chan = std::make_shared<sec::Channel>(keys.h2c, keys.c2h);
      g.sid = sid;
      g.confirm = keys.confirm;
      g.peer_heard_us = now;
      g_peer_since = now;
      g.peer_clip = (hm.flags & wire::kHelloFlagClipboard) != 0;
      g.peer_audio = (hm.flags & wire::kHelloFlagAudio) != 0;
      g.audio_on = true;
      g.host_mute = false;
      g_list_sent_ver = 0;  // 新连接：马上发一次屏幕表
      g_in_seq.Reset();
      if (g_files) g_files->SetPeer(true, (hm.flags & wire::kHelloFlagFiles) != 0);
      if (g_clip) g_clip->SetActive(g.peer_clip);
      g.want_key = true;
      g.rebuild_cap = true;
      g.streaming = true;
      send_ack();
      continue;
    }
    if (!is_peer) continue;
    if (g_clip && g_clip->HandlePacket(h->type, body, blen)) continue;
    if (g_files && g_files->HandlePacket(h->type, body, blen)) continue;

    switch (h->type) {
      case wire::MsgType::Nack: {
        if (blen < sizeof(wire::NackMsg)) break;
        auto* nm = reinterpret_cast<const wire::NackMsg*>(body);
        size_t cnt = std::min<size_t>(nm->count, (blen - sizeof(wire::NackMsg)) / 4);
        std::vector<uint32_t> seqs(cnt);
        std::memcpy(seqs.data(), body + sizeof(wire::NackMsg), cnt * 4);
        sender->OnNack(seqs.data(), cnt);
        break;
      }
      case wire::MsgType::DragOutReq:  // 控制端拖到远程窗口外面了
        if (blen >= sizeof(wire::DragOutReqMsg)) {
          const uint32_t press = reinterpret_cast<const wire::DragOutReqMsg*>(body)->press;
          const bool dragging = injector->left_dragging();
          if (dragging) {
            drag_queried_gen = injector->drag_gen();
            StartDragQuery(drag_queried_gen, injector->drag_start());
          }
          AnswerDragOut(sock, press, dragging, injector->drag_gen());
        }
        break;
      case wire::MsgType::KeyframeReq:
        g.want_key = true;
        break;
      case wire::MsgType::VideoPause:
        if (blen >= sizeof(wire::VideoPauseMsg)) {
          const bool p = reinterpret_cast<const wire::VideoPauseMsg*>(body)->paused != 0;
          if (p != g.paused.exchange(p)) {
            log::Conn("控制端{}这一路画面", p ? "切到别的屏，暂停" : "切回来，恢复");
            // 现象：「点了两下，另一块屏点不了」。原因：屏 2 的进程切走后全局左键一直按着，
            // 屏 1 的点击全成了拖动。鼠标按钮状态整台电脑只有一份，切走的这一路按着的键 / 按钮一律松开
            if (p && (injector->held_buttons() || injector->held_keys())) {
              log::Conn("这一路切走时还按着 {} 个鼠标按钮、{} 个键：全部松开", injector->held_buttons(), injector->held_keys());
              injector->ReleaseAll();
            }
            if (!p) {
              g.want_key = true;
              g.refresh_cap = true;
            }
          }
        }
        break;
      case wire::MsgType::Input: {
        if (blen < sizeof(wire::InputMsg)) break;
        wire::InputMsg m;
        std::memcpy(&m, body, sizeof(m));
        if (m.kind == wire::InputKind::Probe) {
          if (g.probe_hwnd) PostMessageW(g.probe_hwnd, kMsgProbeToggle, m.probe_id, 0);
        } else if (!g_in_seq.Accept(m)) {
          ++g_in_dups;  // 同一下按键 / 按钮的重发，或者后面的已经执行过了
        } else {
          if (m.kind == wire::InputKind::MouseMoveAbs || m.kind == wire::InputKind::MouseMoveVirt) g_cursor.OnRemoteMove();
          injector->Inject(m);
          if (injector->left_dragging() && injector->drag_gen() != drag_queried_gen) {  // 拖动开始了：先查拖的是不是文件
            POINT c{};
            GetCursorPos(&c);
            const POINT s = injector->drag_start();
            if (std::abs(c.x - s.x) + std::abs(c.y - s.y) > 12) {
              drag_queried_gen = injector->drag_gen();
              StartDragQuery(drag_queried_gen, s);
            }
          }
        }
        break;
      }
      case wire::MsgType::Ping: {
        PacketWriter pw(wire::MsgType::Pong, seq++, h->send_ts_us);  // 原样带回对端时间戳，对端算 RTT
        pw.Put(wire::PongMsg{NowUs()});  // 再带上本机时钟，对端算时钟差 → 画面延迟
        reply_peer(pw);
        break;
      }
      case wire::MsgType::Stats:
        if (blen >= sizeof(wire::StatsMsg)) {
          wire::StatsMsg sm;
          std::memcpy(&sm, body, sizeof(sm));
          wire::StatsDelayExt ext{};
          const bool has_ext = blen >= sizeof(sm) + sizeof(ext);
          if (has_ext) std::memcpy(&ext, body + sizeof(sm), sizeof(ext));
          OnStats(sm, has_ext ? &ext : nullptr);
        }
        break;
      case wire::MsgType::PrivacyCtrl:  // 隐私屏：只有主进程管（黑窗口盖所有显示器）
        if (!g_is_child && blen >= sizeof(wire::PrivacyCtrlMsg)) {
          const bool on = reinterpret_cast<const wire::PrivacyCtrlMsg*>(body)->on != 0;
          static bool last_on = false;
          if (on != last_on) log::Conn("控制端要{}隐私屏", on ? "开" : "关");
          last_on = on;
          PanelSetPrivacy(on);
          PacketWriter pw(wire::MsgType::PrivacyState, seq++, now);
          pw.Put(wire::PrivacyStateMsg{static_cast<wire::PrivacyStatus>(PanelPrivacyState()), {}});
          reply_peer(pw);
        }
        break;
      case wire::MsgType::AudioCtrl:
        if (blen >= sizeof(wire::AudioCtrlMsg)) {
          const auto* am = reinterpret_cast<const wire::AudioCtrlMsg*>(body);
          const bool on = am->on != 0, hm = am->host_mute != 0;
          std::lock_guard lk(g.mu);
          if (on != g.audio_on) log::Conn("控制端{}声音", on ? "要" : "静音了，不要");
          if (hm != g.host_mute) log::Conn("控制端要被控电脑{}", hm ? "静音（控制端照样听）" : "恢复出声");
          g.audio_on = on;
          g.host_mute = hm;
        }
        break;
      case wire::MsgType::AddScreen:
        if (blen >= sizeof(wire::AddScreenMsg)) {
          wire::AddScreenMsg m;
          std::memcpy(&m, body, sizeof(m));
          OnAddScreen(m);
        }
        break;
      case wire::MsgType::Bye: {
        std::lock_guard lk(g.mu);
        log::Conn("控制端 {} 主动断开", g.peer.ToString());
        DropPeerLocked();
        if (g_clip) g_clip->SetActive(false);
        injector->ReleaseAll();
        break;
      }
      default:
        break;
    }
  }
  if (g_own_clip) ClipCursor(nullptr);  // 退出时别把光标锁在本屏
}

// ---------------- 远程声音----------------
// 只有主进程采：控制端第 1 块屏的连接要了声音（Hello 带 kHelloFlagAudio）且没静音时才开回环采集；
// 每 10 ms 一包，无损压缩后走加密通道。压完超过 1200 字节就拆成两个 5 ms 的包（单包不超过 MTU）
void AudioLoop(UdpSocket* sock) {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  std::unique_ptr<LoopbackCapture> cap;
  std::vector<int16_t> pending;
  LocalMute local_mute;  // 内部版本 47
  std::vector<uint8_t> enc;
  uint32_t frame_no = 0, seq = 1;
  uint64_t next_try_us = 0, last_fail_log_us = 0, stat_t0 = NowUs(), stat_bytes = 0, stat_pkts = 0;
  constexpr size_t kFrame = wire::kAudioFrameSamples * wire::kAudioChannels;
  auto send = [&](const int16_t* pcm, int n) {
    const wire::AudioCodec codec = audio::Encode(pcm, n, &enc);
    PacketWriter pw(wire::MsgType::Audio, seq++, NowUs());
    pw.Put(wire::AudioHdr{frame_no++, codec, static_cast<uint8_t>(wire::kAudioChannels), static_cast<uint16_t>(n),
                          wire::kAudioRate});
    pw.Append(enc.data(), enc.size());
    SendSealed(sock, pw.data(), pw.size());
    stat_bytes += pw.size();
    ++stat_pkts;
  };
  while (!g.quit) {
    bool want, mute_local;
    {
      std::lock_guard lk(g.mu);
      want = g.peer.valid && g.peer_audio && g.audio_on;
      mute_local = g.peer.valid && g.host_mute;
    }
    local_mute.Set(mute_local);
    if (!want) {
      if (cap) {
        cap.reset();
        log::Info("声音：停止采集");
      }
      pending.clear();
      Sleep(50);
      continue;
    }
    if (!cap) {
      if (NowUs() < next_try_us) {
        Sleep(50);
        continue;
      }
      cap = std::make_unique<LoopbackCapture>();
      if (!cap->Start()) {
        if (NowUs() - last_fail_log_us > 30'000'000) {
          log::Warn("声音：打不开系统声音采集（{}），3 秒后再试", cap->error());
          last_fail_log_us = NowUs();
        }
        cap.reset();
        next_try_us = NowUs() + 3'000'000;
        continue;
      }
      log::Info("声音：开始采集默认播放设备（{}）", cap->description());
      pending.clear();
    }
    if (!cap->Read(&pending)) {
      log::Info("声音：{}，重新打开", cap->error());
      cap.reset();
      next_try_us = NowUs() + 300'000;
      continue;
    }
    // 积压超过 200 ms（卡了一下）：扔掉旧的，别让声音越拖越晚
    if (pending.size() > kFrame * 20) pending.erase(pending.begin(), pending.end() - kFrame * 2);
    size_t off = 0;
    while (pending.size() - off >= kFrame) {
      audio::Encode(pending.data() + off, wire::kAudioFrameSamples, &enc);
      if (enc.size() <= 1200) {
        send(pending.data() + off, wire::kAudioFrameSamples);
      } else {
        const int half = wire::kAudioFrameSamples / 2;
        send(pending.data() + off, half);
        send(pending.data() + off + half * wire::kAudioChannels, half);
      }
      off += kFrame;
    }
    pending.erase(pending.begin(), pending.begin() + off);
    if (NowUs() - stat_t0 >= 10'000'000) {
      if (stat_pkts)
        log::Media("声音：发送 {:.0f} kbps，{} 包 / 10 秒", stat_bytes * 8 / 10'000.0, stat_pkts);
      stat_t0 = NowUs();
      stat_bytes = stat_pkts = 0;
    }
    Sleep(5);
  }
  cap.reset();
  CoUninitialize();
}

BOOL WINAPI OnCtrl(DWORD) {
  g.quit = true;
  return TRUE;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  // 系统服务模式：rc-host.exe --service <平时的参数>。服务（SYSTEM）在用户桌面上以 SYSTEM 身份再启动一个 rc-host，
  // 这样才能操作 VMware 虚拟机画面（vmware-vmx.exe，系统级）等窗口
  if (argc >= 2 && std::wstring(argv[1]) == L"--service") {
    std::wstring child_args;
    for (int i = 2; i < argc; ++i) child_args += std::wstring(i > 2 ? L" " : L"") + L"\"" + argv[i] + L"\"";
    return RunAsService(child_args);
  }
  // 找拖放落点的小帮手，被控端以用户身份临时起它：rc-host.exe --drop-query <x> <y> <管道名>
  if (argc >= 5 && std::wstring(argv[1]) == L"--drop-query") return DropQueryMain(argv[2], argv[3], argv[4]);
  if (argc >= 5 && std::wstring(argv[1]) == L"--drag-query") return DragQueryMain(argv[2], argv[3], argv[4]);  // 内部版本 50
  if (!ParseArgs(argc, argv, &opt)) return 1;
  // 物理像素坐标：采集尺寸、输入映射都不受系统缩放影响
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  timeBeginPeriod(1);
  BoostProcess();
  log::Init("host", true);
  InitComSecurityIfSystem();  // 系统服务方式下让资源管理器能读我们放进剪贴板的远程文件
  g_cursor.Init();
  log::Info("rc-host {}（内部版本 {}）启动，端口 {}", kVersionTextA, kBuild, opt.port);
  {
    bool saved = false;
    g_creds = auth::LoadOrCreateCreds(&saved);
    g_only_local = GetPrivateProfileIntW(L"security", L"only_local", 0, (auth::ConfigDir() + L"\\host.ini").c_str()) != 0;
    wchar_t tv[8]{};
    g_test_all_public = GetEnvironmentVariableW(L"RC_TEST_ALL_PUBLIC", tv, 8) > 0 && tv[0] == L'1';
    log::Info("来连的地址：{}{}", g_only_local ? "只接受局域网 / 本机 / 组网工具里的（host.ini only_local=1）" : "不限（靠密码和输错锁定）",
              g_test_all_public ? "；自测：所有来源当外网地址" : "");
    for (const auto& n : net::LocalNets()) {  // 开机记一下本机有哪些网卡，查「别的组网工具连不上」用
      const uint8_t* b = reinterpret_cast<const uint8_t*>(&n.addr_be);
      log::Info("本机网卡「{}」{}.{}.{}.{}/{}{}", log::Narrow(n.adapter), b[0], b[1], b[2], b[3], n.prefix, n.has_gateway ? "" : "（没有网关，多半是组网工具）");
    }
    log::Info("设备码 {}，连接要密码{}", log::Narrow(auth::FormatId(g_creds.id)),
              saved ? "" : "（设备码文件保存失败：只在这次运行有效，见 %ProgramData%\\RemoteControl）");
  }
  {
    HANDLE tok = nullptr;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    const bool admin = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) &&
                       GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    if (tok) CloseHandle(tok);
    if (IsLocalSystem())
      log::Info("被控端权限：系统服务（SYSTEM，可以操作 VMware 虚拟机、任务管理器等所有窗口）");
    else
      log::Info("被控端权限：{}", admin ? "管理员（任务管理器能操作；VMware 虚拟机画面是系统级，仍点不了，需系统服务方式）"
                                        : "普通（VMware 虚拟机、任务管理器等高权限窗口点不了；要操作它们请以管理员身份运行）");
  }

  auto displays = EnumerateDisplays();
  for (auto& d : displays) {
    log::Info("显示器 {}: {} [{},{} - {},{}] 适配器 {}", d.index, log::Narrow(d.device_name), d.desktop_rect.left,
              d.desktop_rect.top, d.desktop_rect.right, d.desktop_rect.bottom, log::Narrow(d.adapter_name));
  }
  if (opt.list) return 0;

  // 虚拟屏驱动默认装好（不用另外装驱动）：主进程有管理员权限时，后台检查一次，
  // 没装就下载官方安装包、校验签名、静默安装。不影响画面和连接；点「+」时也会再确认一次
  if (!g_is_child && opt.virtual_modes.empty()) {
    std::thread([] {
      Sleep(3000);  // 先让连接和画面起来
      EnsureVdd();
    }).detach();
  }

  // 要串流的屏：默认所有物理屏；--virtual 时物理屏照常在前，新建的虚拟屏接在后面。
  // 内部版本 35 前 --virtual 是「只串流虚拟屏」，内部版本 34 自动装上驱动后，开着「使用虚拟屏」的人连上来就只剩虚拟屏、
  // 找不到自己的屏幕了
  std::vector<int> streams;
  if (!opt.virtual_modes.empty()) {
    std::vector<std::wstring> names;
    if (EnsureVdd()) names = SetupVirtualDisplays(&Vdd(), opt.virtual_modes);
    if (!names.empty()) {
      displays = EnumerateDisplays();
      if (opt.all_displays) {
        for (auto& d : displays)
          if (std::find(names.begin(), names.end(), d.device_name) == names.end()) streams.push_back(d.index);
      } else {
        streams.push_back(opt.display);
      }
      const size_t physical = streams.size();
      for (auto& n : names) {
        auto it = std::find_if(displays.begin(), displays.end(), [&](const DisplayInfo& d) { return d.device_name == n; });
        if (it != displays.end()) {
          streams.push_back(it->index);
          log::Info("虚拟屏 {} = 显示器 {}（{}）[{},{} - {},{}]", streams.size() - physical, it->index, log::Narrow(n),
                    it->desktop_rect.left, it->desktop_rect.top, it->desktop_rect.right, it->desktop_rect.bottom);
        }
      }
      log::Info("串流：物理屏 {} 块 + 虚拟屏 {} 块", physical, streams.size() - physical);
    } else {
      log::Error("虚拟屏没建好（见上面的原因），只串流物理屏");
    }
  }
  if (streams.empty()) {
    if (opt.all_displays)
      for (auto& d : displays) streams.push_back(d.index);
    else
      streams.push_back(opt.display);
  }

  // 子进程（--child）带了 --display-name：按名字找回自己那块（显示器增减后编号会变）
  if (!opt.display_name.empty()) {
    for (auto& d : displays)
      if (d.device_name == opt.display_name && streams.size() == 1 && streams[0] != d.index) {
        log::Info("显示器编号变了：{} 现在是 {}（原来 {}）", log::Narrow(d.device_name), d.index, streams[0]);
        streams[0] = d.index;
      }
  }

  // 分屏：本进程负责 streams[0]，其余每块起一个子进程（端口 +N，不显示探针）。
  // 子进程挂在「关闭即全部结束」的作业对象上：关掉主窗口，所有屏幕一起停。
  // 每一路记进屏幕表，之后 ScreenWatchLoop 每 2 秒查新显示器、拉起退出的子进程
  opt.display = streams[0];
  if (opt.display >= 0 && opt.display < static_cast<int>(displays.size()) && opt.display_name.empty())
    opt.display_name = displays[opt.display].device_name;
  {
    std::lock_guard lk(g_slots_mu);
    for (size_t k = 0; k < streams.size() && k < static_cast<size_t>(wire::kMaxScreens); ++k) {
      if (streams[k] < 0 || streams[k] >= static_cast<int>(displays.size())) continue;
      const DisplayInfo& d = displays[streams[k]];
      StreamSlot s;
      s.k = static_cast<int>(k);
      s.device = d.device_name;
      s.rect = d.desktop_rect;
      s.virt = !opt.virtual_modes.empty() && d.adapter_name.find(L"Parsec") != std::wstring::npos;
      s.spawned_us = NowUs();
      if (k > 0) s.proc = SpawnStreamChild(d, static_cast<int>(k));
      g_slots.push_back(s);
    }
    UpdateStreamCountLocked();
    g_last_refresh_us = NowUs();
  }
  if (streams.size() <= 1) log::Info("分屏：只有一路（显示器 {}）", opt.display);
  if (!g_is_child && opt.all_displays) std::thread(ScreenWatchLoop).detach();

  // 帧率默认跟随被采集显示器的刷新率
  if (opt.fps == 0) {
    int hz = 60;
    if (opt.display >= 0 && opt.display < static_cast<int>(displays.size())) {
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      if (EnumDisplaySettingsW(displays[opt.display].device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
          dm.dmDisplayFrequency > 1)
        hz = static_cast<int>(dm.dmDisplayFrequency);
    }
    opt.fps = std::clamp(hz, 30, 240);
    log::Info("帧率上限 {} fps（跟随显示器 {} 的刷新率）", opt.fps, opt.display);
  }

  UdpSocket sock;
  if (!sock.Bind(opt.port)) return 2;
  CheckFirewall(opt.port);
  g.target_kbps = std::min(opt.start_bitrate_kbps, opt.bitrate_kbps);

  VideoSender sender([&](const uint8_t* d, size_t n) { SendSealed(&sock, d, n); });
  sender.SetPacingRate(opt.pace_mbps * 1'000'000);
  if (opt.loss > 0) {
    sender.SetLossInjection(opt.loss);
    log::Warn("已开启丢包注入 {:.1f}%", opt.loss * 100);
  }

  SendInputInjector injector;
  RECT target{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
  if (opt.display >= 0 && opt.display < static_cast<int>(displays.size())) target = displays[opt.display].desktop_rect;
  injector.SetTargetRect(target);

  if (opt.probe) {
    g.probe_hwnd = CreateProbeWindow(target);
    log::Info("延迟探针色块已显示在被采集屏幕左上角");
  }

  if (opt.clipboard) {
    g_clip = std::make_unique<ClipboardSync>(
        [&sock](wire::MsgType t, const std::vector<uint8_t>& body) {
          static std::atomic<uint32_t> cseq{1};
          {
            std::lock_guard lk(g.mu);
            if (!g.peer_clip) return;  // 控制端关了剪贴板同步
          }
          PacketWriter pw(t, cseq++, NowUs());
          pw.Append(body.data(), body.size());
          SendSealed(&sock, pw.data(), pw.size());
        },
        "被控端");
    g_clip->SetActive(false);  // 控制端连上（并且要剪贴板）才开始收发
  }

  // 内部版本 41：文件传输。每个进程都有：拖放由落点那块屏的进程收；复制粘贴只走主进程（剪贴板在主进程）
  g_files = std::make_unique<FileService>(
      [&sock](wire::MsgType t, const std::vector<uint8_t>& body) {
        static std::atomic<uint32_t> fseq{1};
        PacketWriter pw(t, fseq++, NowUs());
        pw.Append(body.data(), body.size());
        SendSealed(&sock, pw.data(), pw.size());
      },
      "被控端");
  g_files->drop_folder = [&injector](const FileList& l, std::wstring* where) {
    const RECT r = injector.target();
    const POINT pt{r.left + static_cast<LONG>(static_cast<int64_t>(l.drop_x) * (r.right - r.left - 1) / 65535),
                   r.top + static_cast<LONG>(static_cast<int64_t>(l.drop_y) * (r.bottom - r.top - 1) / 65535)};
    return FolderAtPoint(pt, where);
  };
  if (g_clip) {
    g_fileclip = std::make_unique<RemoteFilesClipboard>(g_files.get());
    g_files->on_clipboard_list = [](std::shared_ptr<const FileList> l) { g_fileclip->Put(std::move(l)); };
    g_clip->on_copy_files = [](std::vector<std::wstring> paths) {
      if (!g_files->peer_files()) return;  // 对方是旧版本，不会收文件
      std::wstring err;
      g_files->Offer(paths, wire::FilePurpose::Clipboard, 0, 0, &err);
    };
  }

  SetConsoleCtrlHandler(OnCtrl, TRUE);
  std::thread cap_thread(CaptureLoop, &sock, &sender);
  std::thread recv_thread(RecvLoop, &sock, &sender, &injector);
  std::thread audio_thread;
  if (!g_is_child) audio_thread = std::thread(AudioLoop, &sock);  // 远程声音只由主进程采
  if (!g_is_child) PanelStart([] { g_kick = true; });  // 被控端侧边栏：被控制时才出现
  log::Info("等待控制端连接…（Ctrl+C 退出）");

  // 主线程跑消息循环（探针窗口需要）
  while (!g.quit) {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&m);
      DispatchMessageW(&m);
    }
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
  }
  cap_thread.join();
  recv_thread.join();
  if (audio_thread.joinable()) audio_thread.join();
  g_cursor.Shutdown();
  if (g_clip) g_clip->on_copy_files = nullptr;
  g_fileclip.reset();
  g_files.reset();
  g_clip.reset();
  injector.ReleaseAll();
  timeEndPeriod(1);
  log::Info("rc-host 退出");
  return 0;
}
