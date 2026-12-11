// rc-client：控制端（M1）。UDP 接收 → 重组/NACK → 解码 → D3D11 渲染；采集本地键鼠发给被控端。
// 线程：UI（窗口+钩子+发输入）/ 网络（收包、NACK、Ping、统计、探针）/ 渲染（解码+绘制）。
#include <windows.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "client/audio/audio_player.h"
#include "client/decode/decoder.h"
#include "client/latency_probe.h"
#include "client/render/d3d11_renderer.h"
#include "client/session_window.h"
#include "client/transport/video_receiver.h"
#include "common/audio_codec.h"
#include "common/clipboard_sync.h"
#include "common/clock.h"
#include "common/device_auth.h"
#include "common/file_clipboard.h"
#include "common/file_transfer.h"
#include "common/input_seq.h"
#include "common/log.h"
#include "common/version.h"
#include "common/secure_channel.h"
#include "common/realtime.h"
#include "common/udp_socket.h"
#include "common/ui_dialog.h"
#include "protocol/rc_wire.h"

using namespace rc;
using namespace rc::client;

namespace {

constexpr uint32_t kBuild = kInternalBuild;  // 见 common/version.h

struct Options {
  std::string host;
  uint16_t port = wire::kDefaultPort;
  int measure = 0;
  std::string decoder = "auto";
  bool input = true;
  bool fullscreen = false;
  int width = 1280, height = 720;  // 连上前的初始大小；连上后按画面自动调成 1:1（除非给了 --size）
  bool size_given = false;
  int screens = 1;       // 分屏：被控端第 k 块屏用端口 +k，各开一个窗口（被控端须 --display all）
  int screen_index = 0;  // 本窗口对应第几块屏（内部用：主进程给子进程传）
  DWORD group = 0;       // 同一次连接的标识（内部用：第 1 块屏进程的 PID，主进程给子进程传）
  DWORD dock = 0;        // 内部用：一开始放进哪个窗口组（「+」加的新屏放进点「+」的那个窗口）
  int virtual_no = 0;    // 内部用：第几块「+」加的虚拟屏
  bool take_over = false;  // 内部用：窗口建好马上切过去（「+」加的新屏）
  bool clipboard = true;  // 剪贴板同步；只有第 1 块屏的窗口负责
  std::wstring password;  // 连接密码：--password 或环境变量 RC_PASSWORD（界面用环境变量传，不出现在命令行里）
};

void PrintHelp() {
  std::printf(
      "rc-client（控制端 M1）\n"
      "用法: rc-client <被控端IP> [选项]\n"
      "  --port N          被控端端口（默认 %u）\n"
      "  --measure N       连上后自动做 N 次延迟测量（被控端须带 --probe）\n"
      "  --decoder X       auto | mf-hw | mf-sw | openh264（默认 auto）\n"
      "  --no-input        只看不控（同机回环测试时用）\n"
      "  --fullscreen      全屏启动\n"
      "  --size WxH        固定窗口客户区大小（默认：连上后自动和画面一样大，放不下就最大化）\n"
      "  --no-clipboard    不同步剪贴板\n"
      "  --password X      连接密码（也可用环境变量 RC_PASSWORD）\n"
      "  --screens N       分屏：同时打开被控端 N 块屏幕，每块一个窗口，第 k 块放到本机第 k 块显示器上\n"
      "                    （被控端须用 --display all 启动）\n"
      "本地快捷键：Ctrl+Alt+Q 断开，+F 全屏切换，+M 开始 100 次延迟测量，+S 参数浮层开关，"
      "+G 切换游戏模式（相对鼠标），+1～8 切到第几个标签\n",
      wire::kDefaultPort);
}

bool ParseArgs(int argc, wchar_t** argv, Options* o) {
  for (int i = 1; i < argc; ++i) {
    std::wstring a = argv[i];
    auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
    if (a == L"--port") o->port = static_cast<uint16_t>(_wtoi(next().c_str()));
    else if (a == L"--measure") o->measure = _wtoi(next().c_str());
    else if (a == L"--decoder") o->decoder = log::Narrow(next());
    else if (a == L"--no-input") o->input = false;
    else if (a == L"--fullscreen") o->fullscreen = true;
    else if (a == L"--size") o->size_given = swscanf_s(next().c_str(), L"%dx%d", &o->width, &o->height) == 2;
    else if (a == L"--password") o->password = next();
    else if (a == L"--no-clipboard") o->clipboard = false;
    else if (a == L"--screens") o->screens = std::clamp(_wtoi(next().c_str()), 1, 8);
    else if (a == L"--screen-index") o->screen_index = std::clamp(_wtoi(next().c_str()), 0, 7);
    else if (a == L"--group") o->group = static_cast<DWORD>(_wtoi64(next().c_str()));
    else if (a == L"--dock") o->dock = static_cast<DWORD>(_wtoi64(next().c_str()));
    else if (a == L"--virtual-no") o->virtual_no = std::clamp(_wtoi(next().c_str()), 0, 8);
    else if (a == L"--take-over") o->take_over = true;
    else if (a.size() && a[0] != L'-' && o->host.empty()) o->host = log::Narrow(a);
    else { PrintHelp(); return false; }
  }
  if (o->host.empty()) {
    PrintHelp();
    return false;
  }
  return true;
}

Options opt;
std::atomic<bool> g_quit{false};
std::atomic<bool> g_need_key{false};
// 标签页：本窗口没被选中时为 true，网络线程通知被控端暂停这一路；第 2 块屏起一开始都是藏着的
std::atomic<bool> g_paused{false};
std::atomic<bool> g_redraw{false};  // 画面方式 / 平移变了：渲染线程没新帧也要重画
HWND g_hwnd = nullptr;
UdpSocket g_sock;
Endpoint g_host;
LatencyProbe g_probe;

// 网络线程 → 渲染线程
std::mutex g_q_mu;
std::condition_variable g_q_cv;
std::deque<VideoReceiver::Frame> g_queue;

// 渲染线程统计（网络线程每秒汇总）
std::atomic<uint32_t> g_rendered{0}, g_decoded{0};
std::atomic<uint64_t> g_decode_us{0}, g_render_us{0};
std::atomic<uint32_t> g_decode_fail{0};
std::atomic<const char*> g_decoder_name{"-"};
std::atomic<D3D11Renderer*> g_renderer{nullptr};  // UI 线程读画面矩形用
std::mutex g_toolbar_mu;  // 渲染器建好之前设置的工具条先存这里
Toolbar g_toolbar;
// 画面延迟：被控端采集那一刻 → 本机上屏（Present）那一刻，用 Ping/Pong 估出的时钟差换算到同一时钟
std::atomic<int64_t> g_clock_off_us{0};  // 被控端时钟 - 本机时钟
std::atomic<bool> g_clock_ok{false};
std::atomic<uint64_t> g_lat_sum_us{0}, g_lat_max_us{0};
std::atomic<uint32_t> g_lat_n{0};
std::atomic<uint32_t> g_dec_no_output{0};  // 送进解码器却没当场出画面的帧（解码器在攒帧 = 额外延迟）

uint32_t g_seq = 1;
std::mutex g_send_mu;

// 加密通道：收到被控端的握手后建立；只有网络线程改它（拿着 g_send_mu），网络线程自己读不用锁
std::shared_ptr<sec::Channel> g_chan;

// Hello 走明文（握手还没完成）；其他消息一律加密，没有通道就不发
void SendSimple(wire::MsgType t, const void* body = nullptr, size_t n = 0) {
  std::lock_guard lk(g_send_mu);
  PacketWriter pw(t, g_seq++, NowUs());
  if (body) pw.Append(body, n);
  if (t == wire::MsgType::Hello) {
    g_sock.SendTo(g_host, pw.data(), pw.size());
    return;
  }
  if (!g_chan) return;
  thread_local std::vector<uint8_t> out;
  g_chan->Seal(pw.data(), pw.size(), &out);
  g_sock.SendTo(g_host, out.data(), out.size());
}

std::unique_ptr<ClipboardSync> g_clip;  // 只有第 1 块屏的窗口有
// 内部版本 41：文件传输。每块屏的进程都有（拖进哪个窗口就由那个窗口的连接传）；剪贴板里的文件只走第 1 块屏
std::unique_ptr<FileService> g_files;
std::unique_ptr<RemoteFilesClipboard> g_fileclip;
std::atomic<bool> g_host_dragout{false};  // 被控端能把拖着的文件交过来
// 远程声音，也只有第 1 块屏的进程有。g_audio_on = 没静音（告诉被控端要不要发）
std::unique_ptr<AudioPlayer> g_audio;
std::atomic<bool> g_audio_on{true};
std::atomic<bool> g_host_mute{false};  // 要被控电脑自己别出声（我这边照样听）
std::atomic<bool> g_audio_dirty{true};  // 静音状态变了：马上告诉被控端
// 隐私屏，也只有第 1 块屏的进程管。每次打开连接都从关开始；断线重连后按开关补发
std::atomic<bool> g_privacy_want{false};
std::atomic<bool> g_privacy_dirty{false};
uint64_t g_privacy_asked = 0;   // 网络线程：刚要求开的时刻（等对方回状态，3 秒没回 = 对方是旧版本）
// 被控端屏幕表。g_screens_seen = 这次连接已经开过窗口的第几路（位掩码），新出现的实体屏自动开
std::atomic<uint32_t> g_screens_seen{0};

// 标签栏「+」加虚拟屏：只有第 1 块屏的进程管。任何窗口点「+」都转到它的窗口，
// 网络线程请被控端加屏，加好后起一个新的控制端进程接这块屏
struct AddScreenReq {
  DWORD dock = 0;
  int w = 1920, h = 1080, hz = 60;
};
std::mutex g_add_mu;
bool g_add_want = false;
AddScreenReq g_add_req;
int g_virtual_added = 0;  // 这次连接已经加了几块（给新标签起名「虚拟屏 N」）
void SpawnScreen(int k, DWORD dock, int virtual_no, bool take_over = false);

std::atomic<bool> g_host_captured{false};  // 被控端前台程序抓住了光标（游戏）
wire::CursorKind g_last_shape = wire::CursorKind::Arrow;  // 网络线程用：形状变了才通知窗口
std::atomic<uint32_t> g_inputs_sent{0};  // 诊断：每秒发出的键鼠事件数（不含延迟探针）

// 被控端认序号时，按键 / 按钮 / 滚轮 / ReleaseAll 带序号，立即发一遍，10 ms、40 ms 后网络线程各补一遍
std::atomic<bool> g_peer_input_seq{false};
std::atomic<bool> g_toast_refresh{false};  // 点了侧边栏（展开 / 收起 / 取消）：马上刷新
std::atomic<bool> g_side_open{true};       // 传输侧边栏展开着。每次新的传输都先展开，用户点「›」才收起（只管这一次）
std::mutex g_resend_mu;
struct InputResend {
  wire::InputMsg m;
  uint64_t due_us;
};
std::vector<InputResend> g_resend;
uint16_t g_input_seq = 0;  // 只在发输入的地方改（窗口线程 + 网络线程的探针不带序号）

void SendInputMsg(const wire::InputMsg& in) {
  wire::InputMsg m = in;
  if (m.kind != wire::InputKind::Probe) g_inputs_sent++;
  if (g_peer_input_seq && InputNeedsSeq(m.kind)) {
    std::lock_guard lk(g_resend_mu);
    if (++g_input_seq == 0) g_input_seq = 1;
    SetInputSeq(&m, g_input_seq);
    const uint64_t now = NowUs();
    g_resend.push_back({m, now + 10'000});
    g_resend.push_back({m, now + 40'000});
  }
  SendSimple(wire::MsgType::Input, &m, sizeof(m));
}

// 网络线程每圈调一次：到点的补发
void FlushInputResends(uint64_t now) {
  std::vector<wire::InputMsg> out;
  {
    std::lock_guard lk(g_resend_mu);
    if (g_resend.empty()) return;
    for (auto it = g_resend.begin(); it != g_resend.end();) {
      if (it->due_us <= now) {
        out.push_back(it->m);
        it = g_resend.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const auto& m : out) SendSimple(wire::MsgType::Input, &m, sizeof(m));
}

void SetTitle(const std::wstring& s) { PostMessageW(g_hwnd, kMsgSetTitle, 0, reinterpret_cast<LPARAM>(new std::wstring(s))); }

std::wstring Widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// 文件传输侧边栏的内容。文字都短
D3D11Renderer::SideInfo SideFor(const FileService::Progress& p) {
  D3D11Renderer::SideInfo s;
  if (!p.show) return s;
  s.show = true;
  s.open = g_side_open.load();
  const std::wstring files = std::format(L"{} 个文件，{}", p.files, SizeText(p.total));
  s.line1 = files;
  if (p.canceled) {
    s.state = 2;
    s.head = L"已取消传输";
  } else if (p.failed) {
    s.state = 2;
    s.head = p.outgoing ? L"文件没传完" : L"文件没收完";
  } else if (p.finished) {
    s.state = 1;
    s.head = p.outgoing ? L"已传到" + (p.where.empty() ? std::wstring(L"对方") : p.where) : L"已收到文件";
    s.frac = 1.0f;
  } else {
    s.head = p.outgoing ? L"正在传给对方" : L"正在接收";
    s.frac = p.total ? static_cast<float>(static_cast<double>(p.done) / static_cast<double>(p.total)) : 0.0f;
    s.line2 = std::format(L"{}%", static_cast<int>(s.frac * 100));
    if (p.bytes_per_s > 1) s.line2 += L"  ·  " + SizeText(static_cast<uint64_t>(p.bytes_per_s)) + L"/秒";
    s.cancel = p.outgoing && p.can_cancel;
  }
  return s;
}

// ---------------- 网络线程 ----------------
void NetLoop() {
  BoostThread();  // 收包要及时，晚收一点画面就晚一点
  VideoReceiver rx(
      [](const std::vector<uint32_t>& seqs) {
        std::vector<uint8_t> body(sizeof(wire::NackMsg) + seqs.size() * 4);
        wire::NackMsg nm{static_cast<uint16_t>(seqs.size())};
        std::memcpy(body.data(), &nm, sizeof(nm));
        std::memcpy(body.data() + sizeof(nm), seqs.data(), seqs.size() * 4);
        SendSimple(wire::MsgType::Nack, body.data(), body.size());
      },
      [] { SendSimple(wire::MsgType::KeyframeReq); });

  std::vector<uint8_t> buf(64 * 1024);
  bool connected = false;
  uint64_t last_hello = 0, last_ping = 0, last_stats = 0, last_report = NowUs(), last_heard = 0;
  double rtt_ms = 0, srtt_ms = 0;
  // 排队延迟：窗口内最大往返 + 最近 10 秒每秒最小往返里的最小值（底数），随 Stats 报给被控端
  uint64_t rtt_win_max_us = 0;
  uint64_t rtt_sec_min_us[10] = {};
  uint64_t rtt_sec_idx = 0;
  uint64_t bytes = 0;
  uint32_t frames_in = 0;
  uint64_t assembly_us = 0;
  VideoReceiver::Stats win{};  // 统计窗口累计（给被控端的 Stats 每 500ms 一次）
  uint32_t pkts_since_stats = 0;
  std::string enc_name = "-";
  uint64_t waiting_since = 0, last_wait_report = 0;
  // 连接密码 + 加密握手：被控端发来会话号和它的点后，之后的 Hello 都带上 HelloAuth2
  bool have_chal = false;
  wire::HelloAuth2 hello_auth{};
  sec::Sid cur_sid{};
  const wire::HelloMsg hello_msg{kBuild, 0,
                                 static_cast<uint16_t>((g_clip ? wire::kHelloFlagClipboard : 0) | wire::kHelloFlagSecure |
                                                       (g_audio ? wire::kHelloFlagAudio : 0) |
                                                       (g_files ? wire::kHelloFlagFiles : 0)), 0};
  auto send_hello = [&] {
    std::vector<uint8_t> b(sizeof(wire::HelloMsg) + (have_chal ? sizeof(wire::HelloAuth2) : 0));
    std::memcpy(b.data(), &hello_msg, sizeof(hello_msg));
    if (have_chal) std::memcpy(b.data() + sizeof(hello_msg), &hello_auth, sizeof(hello_auth));
    SendSimple(wire::MsgType::Hello, b.data(), b.size());
  };
  std::vector<uint8_t> plain;
  // 密码问题没法靠重试解决：主窗口弹窗说明后退出（分屏的其他窗口不弹，跟着主窗口一起关）
  auto fail_exit = [&](const wchar_t* title, const wchar_t* msg) {
    log::Error("{}：{}", log::Narrow(title), log::Narrow(msg));
    if (opt.screen_index == 0) rc::ui::Dialog(nullptr, rc::ui::Tone::Warn, title, msg);  // 网络线程里弹：不挂主窗口，免得跨线程等它
    g_quit = true;
    // 第 1 块屏出错 = 整个连接结束（关所有标签）；其他屏只关自己（那个标签点了会提示不在）
    PostMessageW(g_hwnd, opt.screen_index == 0 ? kMsgDisconnectAll : kMsgGroupClose, 0, 0);
  };

  bool ever_connected = false;
  const uint64_t started_us = NowUs();
  bool sent_paused = false;  // 上次告诉被控端的暂停状态（新连接上时被控端会重置为不暂停）
  bool add_active = false;  // 「+」请求进行中：每秒重发一次，直到被控端回结果（加一块屏要几秒）
  uint32_t add_id = GetTickCount() | 1;
  uint64_t add_started = 0, add_last_send = 0;
  AddScreenReq add_cur;
  uint64_t last_pause_send = 0;
  while (!g_quit) {
    uint64_t now = NowUs();
    if (connected) ever_connected = true;
    // 一次都没连上、对方 15 秒没有任何回应：多半是对方不在线（没开被控、关机、断网），别让人对着黑屏干等
    if (!ever_connected && last_heard == 0 && now - started_us > 15'000'000) {
      fail_exit(L"对方没有回应", L"对方可能没开始被控，或者电脑关机、断网了。");
      break;
    }
    if (!connected && now - last_hello > 500'000) {
      send_hello();
      last_hello = now;
      // 连不上时别只给黑屏：每 5 秒在日志、控制台和标题里说明可能原因
      if (!waiting_since) waiting_since = now;
      if (uint64_t s = (now - waiting_since) / 1'000'000; s >= 5 && s / 5 != last_wait_report) {
        last_wait_report = s / 5;
        log::Warn("已等待 {} 秒，被控端 {} 没有回应。请检查：①被控端 rc-host 窗口是否开着；②IP 是否正确；"
                  "③被控端防火墙是否放行 rc-host（看被控端窗口里「防火墙检查」那一行）",
                  s, g_host.ToString());
        SetTitle(std::format(L"BlinkDesk - {} 秒没有回应：检查被控端是否运行、IP、防火墙", s));
      }
    }
    if (connected) waiting_since = last_wait_report = 0;
    if (connected && now - last_heard > 5'000'000) {
      log::Conn("5 秒没收到被控端数据，判定断线，开始重连");
      if (g_files) g_files->SetPeer(false, false);
      g_peer_input_seq = false;
      if (g_fileclip) g_fileclip->Clear();
      SetTitle(L"BlinkDesk - 连接丢失，正在重连…");
      connected = false;
    }

    Endpoint from;
    int n = g_sock.RecvFrom(buf.data(), buf.size(), &from, 2);
    now = NowUs();
    // 加密包解开后按里面的原始包处理；明文只认握手和拒绝
    const uint8_t* pkt = buf.data();
    size_t plen = n > 0 ? static_cast<size_t>(n) : 0;
    bool ok_pkt = n > 0 && from == g_host && wire::ValidHeader(buf.data(), n);
    if (ok_pkt && sec::IsSecurePacket(buf.data(), n)) {
      ok_pkt = g_chan && g_chan->Open(buf.data(), n, &plain) && wire::ValidHeader(plain.data(), plain.size());
      pkt = plain.data();
      plen = plain.size();
    } else if (ok_pkt) {
      const auto t = reinterpret_cast<const wire::Header*>(buf.data())->type;
      ok_pkt = !connected && (t == wire::MsgType::SecureChallenge || t == wire::MsgType::AuthChallenge ||
                              t == wire::MsgType::Error);
    }
    if (ok_pkt) {
      last_heard = now;
      auto* h = reinterpret_cast<const wire::Header*>(pkt);
      const uint8_t* body = pkt + sizeof(wire::Header);
      size_t blen = plen - sizeof(wire::Header);
      if (!(g_clip && g_clip->HandlePacket(h->type, body, blen)) &&  // 剪贴板、文件传输的包交给它们，别的照旧
          !(g_files && g_files->HandlePacket(h->type, body, blen)))
      switch (h->type) {
        case wire::MsgType::HelloAck:
          if (blen >= wire::kHelloAckV1Size && !connected) {
            wire::HelloAckMsg ack{};
            std::memcpy(&ack, body, std::min(blen, sizeof(ack)));  // 旧被控端没有屏幕位置字段，补零
            const auto* a = &ack;
            static const char* kEnc[] = {"?", "NVENC", "OpenH264"};
            enc_name = a->encoder_kind < 3 ? kEnc[a->encoder_kind] : "?";
            log::Conn("已连接 {}：{}x{}@{} {} kbps", g_host.ToString(), a->width, a->height, a->fps, a->bitrate_kbps);
            connected = true;
            sent_paused = false;
            if (blen >= sizeof(wire::HelloAckMsg) && a->screen_right > a->screen_left) {
              // 告诉窗口线程：这一路是被控端虚拟桌面上的哪块（分屏拖动跨窗口时要用）
              PostMessageW(g_hwnd, kMsgHostScreen, 0,
                           reinterpret_cast<LPARAM>(new RECT{a->screen_left, a->screen_top, a->screen_right,
                                                             a->screen_bottom}));
            }
            if (!opt.size_given) PostMessageW(g_hwnd, kMsgFitVideo, a->width, a->height);
            if (opt.measure > 0 && !g_probe.active()) g_probe.Start(opt.measure, 200'000);
            {
              wire::HelloAckExt ext{};
              const bool has_ext = blen >= sizeof(wire::HelloAckMsg) + sizeof(ext);
              if (has_ext) std::memcpy(&ext, body + sizeof(wire::HelloAckMsg), sizeof(ext));
              if (has_ext) log::Conn("被控端内部版本 {}{}", ext.host_build, (ext.host_flags & wire::kHostFlagFiles) ? "，会传文件" : "");
              if (g_files) g_files->SetPeer(true, has_ext && (ext.host_flags & wire::kHostFlagFiles));
              g_host_dragout = has_ext && (ext.host_flags & wire::kHostFlagDragOut);
              g_peer_input_seq = has_ext && (ext.host_flags & wire::kHostFlagInputSeq);
            }
            if (g_clip) g_clip->PushCurrent();  // 连之前复制的东西，连上就能在对面粘贴
          }
          break;
        case wire::MsgType::VideoFrag:
          if (blen >= sizeof(wire::VideoFragHdr)) {
            if (!connected) connected = true;  // HelloAck 丢了也能继续
            wire::VideoFragHdr fh;
            std::memcpy(&fh, body, sizeof(fh));
            if (fh.encoder_kind == 1) enc_name = "NVENC";
            else if (fh.encoder_kind == 2) enc_name = "OpenH264";
            rx.OnPacket(h->seq, fh, body + sizeof(fh), blen - sizeof(fh), now);
            bytes += n;
            pkts_since_stats++;
          }
          break;
        case wire::MsgType::Pong:
          if (blen >= sizeof(wire::PongMsg)) {
            // 时钟差 = 被控端时钟 - 本机时钟，按「回包时刻在往返中点」估算；取最近 32 次（约 6 秒）里往返最短的那次（排队最少，最准）
            static uint64_t samp_rtt[32];
            static int64_t samp_off[32];
            static int samp_n = 0;
            const uint64_t host_now = reinterpret_cast<const wire::PongMsg*>(body)->host_now_us;
            samp_rtt[samp_n % 32] = now - h->send_ts_us;
            samp_off[samp_n % 32] = static_cast<int64_t>(host_now) - static_cast<int64_t>((h->send_ts_us + now) / 2);
            ++samp_n;
            int best = 0;
            for (int i = 1; i < std::min(samp_n, 32); ++i)
              if (samp_rtt[i] < samp_rtt[best]) best = i;
            g_clock_off_us = samp_off[best];
            g_clock_ok = true;
          }
          rtt_ms = (now - h->send_ts_us) / 1000.0;
          {
            const uint64_t r = now - h->send_ts_us;
            rtt_win_max_us = std::max(rtt_win_max_us, r);
            const uint64_t sec = now / 1'000'000;
            if (sec != rtt_sec_idx) {  // 新的一秒：这一格重新记
              rtt_sec_idx = sec;
              rtt_sec_min_us[sec % 10] = r;
            } else if (!rtt_sec_min_us[sec % 10] || r < rtt_sec_min_us[sec % 10]) {
              rtt_sec_min_us[sec % 10] = r;
            }
          }
          srtt_ms = srtt_ms <= 0 ? rtt_ms : srtt_ms * 0.8 + rtt_ms * 0.2;
          rx.SetRtt(std::max(rtt_ms, srtt_ms));
          break;
        case wire::MsgType::AuthChallenge:  // 内部版本 26、27 的被控端：不支持加密
          fail_exit(L"对方版本太旧", L"请两台电脑都换成最新版本。");
          break;
        case wire::MsgType::SecureChallenge:
          if (blen >= sizeof(wire::SecureChallengeMsg) && !connected) {
            wire::SecureChallengeMsg m;
            std::memcpy(&m, body, sizeof(m));
            if (have_chal && std::memcmp(m.sid, cur_sid.data(), cur_sid.size()) == 0) {
              send_hello();  // 同一个会话：只是我们的回答丢了，再发一次
              last_hello = now;
              break;
            }
            if (opt.password.empty()) {
              fail_exit(L"需要连接密码", L"填上对方的连接密码再连接。");
              break;
            }
            std::memcpy(cur_sid.data(), m.sid, cur_sid.size());
            sec::Share mine;
            sec::Point yb;
            std::memcpy(yb.data(), m.point, yb.size());
            sec::SessionKeys keys;
            if (!sec::MakeShare(m.device_id, opt.password, cur_sid, &mine) ||
                !sec::DeriveSession(m.device_id, cur_sid, mine, mine.point, yb,
                                    reinterpret_cast<const uint8_t*>(&hello_msg), sizeof(hello_msg), &keys)) {
              log::Warn("加密握手数据异常，等被控端重发");
              break;
            }
            std::memcpy(hello_auth.sid, m.sid, sizeof(hello_auth.sid));
            std::memcpy(hello_auth.point, mine.point.data(), sizeof(hello_auth.point));
            std::memcpy(hello_auth.confirm, keys.confirm.data(), sizeof(hello_auth.confirm));
            {
              std::lock_guard lk(g_send_mu);
              g_chan = std::make_shared<sec::Channel>(keys.c2h, keys.h2c);
            }
            if (!have_chal) log::Conn("被控端要连接密码（设备码 {}），已完成加密握手", log::Narrow(auth::FormatId(m.device_id)));
            have_chal = true;
            send_hello();  // 马上回答，不等下一轮
            last_hello = now;
          }
          break;
        case wire::MsgType::Error:
          if (blen >= sizeof(wire::ErrorMsg)) {
            auto code = reinterpret_cast<const wire::ErrorMsg*>(body)->code;
            if (code == wire::ErrorCode::AuthFailed) {
              fail_exit(L"密码不对", L"请向对方确认一下连接密码。");
              break;
            }
            if (code == wire::ErrorCode::AuthLocked) {
              fail_exit(L"密码错太多次", L"请 1 分钟后再试。");
              break;
            }
            if (code == wire::ErrorCode::NeedUpgrade) {
              fail_exit(L"两边版本不一致", L"请两台电脑都换成最新版本。");
              break;
            }
            if (code == wire::ErrorCode::Kicked) {  // 对方在侧边栏上点了「断开」
              fail_exit(L"对方断开了连接", L"对方电脑上的人点了「断开」。");
              break;
            }
            if (code == wire::ErrorCode::NotAllowed) {
              fail_exit(L"对方只让局域网里的电脑连", L"对方设置了只接受局域网和组网工具里的连接。换到同一个网络，或请对方关掉这个设置。");
              break;
            }
            if (code == wire::ErrorCode::EncoderFailed) {  // 对方没有 NVIDIA 显卡，也没放 OpenH264
              fail_exit(L"对方电脑出不了画面", L"对方电脑没有 NVIDIA 显卡，要在它的 BlinkDesk 文件夹里放 openh264-2.4.1-win64.dll（下载方法见使用说明）。");
              break;
            }
            log::Error("被控端拒绝连接，错误码 {}{}", static_cast<int>(code),
                       code == wire::ErrorCode::Busy ? "（已有其他控制端在连）" : "");
            SetTitle(std::format(L"BlinkDesk - 被控端拒绝，错误代码 {}", static_cast<int>(code)));
          }
          break;
        case wire::MsgType::AddScreenReply:
          if (blen >= sizeof(wire::AddScreenReplyMsg)) {
            wire::AddScreenReplyMsg r;
            std::memcpy(&r, body, sizeof(r));
            if (!add_active || r.request_id != add_id || r.status == wire::AddScreenStatus::Busy) break;  // 忙：接着等
            add_active = false;
            if (r.status == wire::AddScreenStatus::Ok) {
              log::Info("「+」被控端已加好虚拟屏：第 {} 路", r.index + 1);
              SpawnScreen(r.index, add_cur.dock, ++g_virtual_added);
            } else {
              log::Warn("「+」被控端加虚拟屏失败，原因码 {}", static_cast<int>(r.status));
              PostMessageW(g_hwnd, kMsgAddScreenFailed, static_cast<WPARAM>(r.status), 0);
            }
          }
          break;
        case wire::MsgType::DragOutReply:  // 内部版本 50
          if (blen >= sizeof(wire::DragOutReplyMsg)) {
            wire::DragOutReplyMsg r;
            std::memcpy(&r, body, sizeof(r));
            log::Info("拖出：被控端回复第 {} 下：{}", r.press,
                      r.result == wire::DragOutResult::Files ? std::format("是文件，清单 #{}", r.list_id)
                      : r.result == wire::DragOutResult::Failed ? std::string("是文件，但被控端没发出清单")
                                                                 : std::string("拖的不是文件"));
            if (r.result == wire::DragOutResult::Failed)
              PostMessageW(g_hwnd, kMsgShowDialog, static_cast<WPARAM>(rc::ui::Tone::Warn),
                           reinterpret_cast<LPARAM>(new DialogText{L"没拖出来", L"对方那边的文件读不了，可能没有权限。"}));
          }
          break;
        case wire::MsgType::PrivacyState:  // 内部版本 46
          if (opt.screen_index == 0 && blen >= sizeof(wire::PrivacyStateMsg)) {
            wire::PrivacyStateMsg ps;
            std::memcpy(&ps, body, sizeof(ps));
            g_privacy_asked = 0;
            const bool bad = ps.state == wire::PrivacyStatus::Unsupported || ps.state == wire::PrivacyStatus::Failed;
            if (bad && g_privacy_want.exchange(false)) {
              SetPrivacy(g_hwnd, false);
              const bool unsup = ps.state == wire::PrivacyStatus::Unsupported;
              log::Warn("隐私屏：对方{}", unsup ? "系统不支持" : "没开成");
              PostMessageW(g_hwnd, kMsgShowDialog, static_cast<WPARAM>(rc::ui::Tone::Warn),
                           reinterpret_cast<LPARAM>(unsup ? new DialogText{L"对方不支持隐私屏", L"对方电脑要 Windows 10 2004 或更新的版本。"}
                                                          : new DialogText{L"隐私屏没开成", L"对方电脑没能盖上黑屏。"}));
            }
          }
          break;
        case wire::MsgType::Audio:  // 内部版本 40
          if (g_audio && blen >= sizeof(wire::AudioHdr)) {
            wire::AudioHdr ah;
            std::memcpy(&ah, body, sizeof(ah));
            static uint32_t next_no = 0;
            static bool have_no = false;
            static std::vector<int16_t> pcm;
            int lost = 0;
            if (have_no && ah.frame_no != next_no) {
              const uint32_t gap = ah.frame_no - next_no;
              if (gap < 1000) lost = static_cast<int>(gap);  // 比期望的新：中间丢了（补静音）
              else if (next_no - ah.frame_no < 50) break;    // 比期望的旧一点：迟到包，扔掉
              // 差得很远：被控端重启过，重新对齐编号
            }
            have_no = true;
            next_no = ah.frame_no + 1;
            if (ah.channels != wire::kAudioChannels || ah.rate != wire::kAudioRate) break;
            if (audio::Decode(ah.codec, body + sizeof(ah), blen - sizeof(ah), ah.samples, &pcm))
              g_audio->Push(pcm.data(), ah.samples, lost);
          }
          break;
        case wire::MsgType::ScreenList:  // 被控端现在有哪几路屏
          if (opt.screen_index == 0 && blen >= sizeof(wire::ScreenListHdr)) {
            const uint8_t cnt = body[0];
            if (blen < sizeof(wire::ScreenListHdr) + cnt * sizeof(wire::ScreenEntry)) break;
            uint32_t phys = 0;
            std::string desc;
            for (uint8_t i = 0; i < cnt; ++i) {
              wire::ScreenEntry e;
              std::memcpy(&e, body + sizeof(wire::ScreenListHdr) + i * sizeof(e), sizeof(e));
              if (e.index >= wire::kMaxScreens) continue;
              const uint32_t bit = 1u << e.index;
              desc += std::format("{}{}{}{}", desc.empty() ? "" : "、", e.index + 1,
                                  e.kind == wire::ScreenKind::Virtual ? "(虚拟)" : "", e.alive ? "" : "(未就绪)");
              if (e.kind != wire::ScreenKind::Physical) {
                g_screens_seen |= bit;  // 虚拟屏由「+」那条路开窗口
                continue;
              }
              phys |= bit;
              // 默认打开全部屏：连上后才认出来的实体屏（以前漏数的、刚接上的）自动开一个标签
              if (e.alive && !(g_screens_seen & bit)) {
                g_screens_seen |= bit;
                log::Info("被控端有屏幕 {}，这次连接还没开，自动打开", e.index + 1);
                SpawnScreen(e.index, 0, 0);
              }
            }
            static std::string last_desc;
            if (desc != last_desc) {
              log::Conn("被控端屏幕表：{}", desc);
              last_desc = desc;
            }
            SetHostPhysicalScreens(g_hwnd, phys);
          }
          break;
        case wire::MsgType::CursorShape:
          if (blen >= sizeof(wire::CursorShapeMsg)) {
            const auto k = reinterpret_cast<const wire::CursorShapeMsg*>(body)->kind;
            if (k != g_last_shape) {
              g_last_shape = k;
              PostMessageW(g_hwnd, kMsgCursorShape, static_cast<WPARAM>(k), 0);
            }
          }
          break;
        case wire::MsgType::CursorState:
          if (blen >= sizeof(wire::CursorStateMsg)) {
            const bool cap = reinterpret_cast<const wire::CursorStateMsg*>(body)->captured != 0;
            if (cap != g_host_captured.exchange(cap)) {
              log::Conn("被控端光标{}：{}", cap ? "被抓住" : "已释放", cap ? "切到游戏模式（相对鼠标）" : "回到桌面模式");
              PostMessageW(g_hwnd, kMsgHostCursor, cap ? 1 : 0, 0);
            }
          }
          break;
        default:
          break;
      }
    }

    rx.Tick(now);
    if (g_need_key.exchange(false)) SendSimple(wire::MsgType::KeyframeReq);
    VideoReceiver::Frame f;
    while (rx.PopFrame(&f)) {
      frames_in++;
      assembly_us += f.complete_us - f.first_packet_us;
      std::lock_guard lk(g_q_mu);
      g_queue.push_back(std::move(f));
      g_q_cv.notify_one();
    }

    {  // 「+」加虚拟屏
      {
        std::lock_guard lk(g_add_mu);
        if (g_add_want && !add_active) {
          g_add_want = false;
          add_cur = g_add_req;
          add_active = true;
          ++add_id;
          add_started = now;
          add_last_send = 0;
        }
      }
      if (add_active && connected && now - add_last_send > 1'000'000) {
        const wire::AddScreenMsg am{add_id, static_cast<uint16_t>(add_cur.w), static_cast<uint16_t>(add_cur.h),
                                    static_cast<uint16_t>(add_cur.hz), 0};
        SendSimple(wire::MsgType::AddScreen, &am, sizeof(am));
        add_last_send = now;
      }
      if (add_active && now - add_started > 240'000'000) {  // 旧版被控端不认识这个消息，不会回
        add_active = false;
        log::Warn("「+」被控端 4 分钟没回结果");
        PostMessageW(g_hwnd, kMsgAddScreenFailed, 255, 0);
      }
    }

    FlushInputResends(now);
    if (uint32_t pid = g_probe.Poll(now)) {
      wire::InputMsg m{};
      m.kind = wire::InputKind::Probe;
      m.probe_id = pid;
      SendInputMsg(m);
    }

    // 标签没选中 → 暂停这一路（每秒重发，丢了也能补上）；切回来 → 恢复并要一个关键帧
    if (connected) {
      const bool want = g_paused.load();
      if (want != sent_paused || (want && now - last_pause_send > 1'000'000)) {
        const wire::VideoPauseMsg pm{static_cast<uint8_t>(want ? 1 : 0), {}};
        SendSimple(wire::MsgType::VideoPause, &pm, sizeof(pm));
        if (want != sent_paused) log::Conn("通知被控端：{}这一路画面", want ? "暂停" : "恢复");
        if (!want && sent_paused) SendSimple(wire::MsgType::KeyframeReq);
        sent_paused = want;
        last_pause_send = now;
      }
    }
    // 声音开关：变了马上发，平时每 2 秒补发（丢了也能补上）
    if (connected && g_audio) {
      static uint64_t last_audio_ctrl = 0;
      if (g_audio_dirty.exchange(false) || now - last_audio_ctrl > 2'000'000) {
        const wire::AudioCtrlMsg am{static_cast<uint8_t>(g_audio_on ? 1 : 0), static_cast<uint8_t>(g_host_mute ? 1 : 0), {}};
        SendSimple(wire::MsgType::AudioCtrl, &am, sizeof(am));
        last_audio_ctrl = now;
      }
    }
    // 隐私屏：变了马上发，平时每 2 秒补发（丢了、断线重连后都能补上）
    if (connected && opt.screen_index == 0) {
      static uint64_t last_privacy = 0;
      const bool dirty = g_privacy_dirty.exchange(false);
      const bool want = g_privacy_want.load();
      if (dirty || now - last_privacy > 2'000'000) {
        const wire::PrivacyCtrlMsg pm{static_cast<uint8_t>(want ? 1 : 0), {}};
        SendSimple(wire::MsgType::PrivacyCtrl, &pm, sizeof(pm));
        last_privacy = now;
        if (dirty) {
          log::Info("隐私屏：请对方{}", want ? "开" : "关");
          g_privacy_asked = want ? now : 0;
        }
      }
      if (want && g_privacy_asked && now - g_privacy_asked > 3'000'000) {  // 对方没回：旧版本
        g_privacy_asked = 0;
        g_privacy_want = false;
        SetPrivacy(g_hwnd, false);
        log::Warn("隐私屏：对方 3 秒没回状态，可能是旧版本");
        PostMessageW(g_hwnd, kMsgShowDialog, static_cast<WPARAM>(rc::ui::Tone::Warn),
                     reinterpret_cast<LPARAM>(new DialogText{L"对方版本太旧", L"两台电脑都换成最新版本才能用隐私屏。"}));
      }
    }
    // 200 ms 一次（原 1 秒），排队一出现半秒内就能报给被控端降码率
    if (connected && now - last_ping > 200'000) {
      SendSimple(wire::MsgType::Ping);
      last_ping = now;
    }
    if (connected && now - last_stats > 500'000) {
      auto s = rx.TakeStats();
      win.packets += s.packets; win.lost += s.lost; win.nacks += s.nacks;
      win.frames_dropped += s.frames_dropped; win.keyreqs += s.keyreqs; win.frames_out += s.frames_out;
      struct {
        wire::StatsMsg sm;
        wire::StatsDelayExt ext;
      } st{};
      st.sm = {static_cast<uint32_t>((now - last_stats) / 1000), s.packets, s.lost, s.frames_out, s.frames_dropped,
                s.nacks};
      uint64_t base = 0;
      for (uint64_t v : rtt_sec_min_us)
        if (v && (!base || v < base)) base = v;
      st.ext = {static_cast<uint32_t>(std::min<uint64_t>(rtt_win_max_us, UINT32_MAX)),
                 static_cast<uint32_t>(std::min<uint64_t>(base, UINT32_MAX))};
      if (g_files && base && rtt_win_max_us > base)
        g_files->SetLinkQueue(static_cast<uint32_t>(std::min<uint64_t>(rtt_win_max_us - base, UINT32_MAX)));
      rtt_win_max_us = 0;
      static_assert(sizeof(st) == sizeof(wire::StatsMsg) + sizeof(wire::StatsDelayExt));
      SendSimple(wire::MsgType::Stats, &st, sizeof(st));
      last_stats = now;
    }
    if (g_audio) {  // 声音诊断：每 10 秒一行
      static uint64_t last_audio_log = now;
      if (now - last_audio_log >= 10'000'000) {
        const auto as = g_audio->TakeStats();
        if (as.pkts || !g_audio_on)
          log::Media("声音：10 秒收到 {} 包，缓冲 {} ms，断音 {} 次，追赶扔掉 {} ms，本机设备{}{}", as.pkts, as.buffered_ms,
                     as.underruns, as.dropped_ms, as.device_ok ? "正常" : "没打开", g_audio_on ? "" : "（静音中）");
        last_audio_log = now;
      }
    }
    if (g_files) {  // 文件传输进度：0.25 秒更新一次；画在右边的侧边栏
      static uint64_t last_toast = 0;
      static bool shown = false;
      if (now - last_toast >= 250'000 || g_toast_refresh.exchange(false)) {
        last_toast = now;
        const FileService::Progress fp = g_files->progress();
        {  // 内部版本 45 诊断：开头进度条乱跳——记下显示的清单换了、进度倒退
          static uint32_t last_id = 0;
          static uint64_t last_done = 0, first_us = 0;
          if (fp.show && fp.list_id != last_id) first_us = now;
          if (fp.show && (fp.list_id != last_id || fp.done < last_done || now - first_us < 3'000'000))
            log::Conn("传输进度：清单 #{} {} / {} 字节 {:.0f} 字节/秒（上次显示 #{} {}）{}", fp.list_id, fp.done, fp.total,
                      fp.bytes_per_s, last_id, last_done, fp.finished ? " 完成" : fp.failed ? " 失败" : "");
          if (fp.show) last_id = fp.list_id, last_done = fp.done;
        }
        {  // 新的一次传输 → 侧边栏先展开（传文件时默认显示，可以手动收起）
          static uint32_t opened_for = 0;
          if (fp.show && fp.list_id != opened_for) {
            opened_for = fp.list_id;
            g_side_open = true;
          }
        }
        const D3D11Renderer::SideInfo side = SideFor(fp);
        if (D3D11Renderer* r = g_renderer.load(); r && (side.show || shown)) {
          r->SetSide(side);
          shown = side.show;
          g_redraw = true;
          g_q_cv.notify_one();
        }
        static uint64_t last_file_log = now;
        if (now - last_file_log >= 10'000'000) {
          last_file_log = now;
          const auto c = g_files->counters();
          if (c.reqs_sent || c.reqs_served)
            log::Conn("文件传输累计：收 {} 字节、发 {} 字节，发请求 {}、重要 {} 块、答请求 {}", c.data_recv, c.data_sent,
                      c.reqs_sent, c.resent_chunks, c.reqs_served);
        }
      }
    }
    if (now - last_report >= 1'000'000) {
      double sec = (now - last_report) / 1e6;
      uint32_t rendered = g_rendered.exchange(0), decoded = g_decoded.exchange(0);
      uint64_t dus = g_decode_us.exchange(0), rus = g_render_us.exchange(0);
      double mbps = bytes * 8 / sec / 1e6;
      double loss = win.packets + win.lost ? 100.0 * win.lost / (win.packets + win.lost) : 0;
      const uint32_t lat_n = g_lat_n.exchange(0);
      const double lat_avg = lat_n ? g_lat_sum_us.exchange(0) / 1000.0 / lat_n : -1;
      const double lat_max = g_lat_max_us.exchange(0) / 1000.0;
      if (!lat_n) g_lat_sum_us = 0;
      const uint32_t dec_late = g_dec_no_output.exchange(0);
      log::Media("接收 {:.1f} fps 显示 {:.1f} fps {:.2f} Mbps RTT {:.1f} ms | 丢包 {:.2f}% NACK {} 丢帧 {} 关键帧请求 {} | "
                 "重组 {:.2f} ms 解码 {:.2f} ms 渲染 {:.2f} ms | 画面延迟 均 {:.1f} 最大 {:.1f} ms 解码未出帧 {} | "
                 "编码 {} 解码 {} | 输入发出 {}",
                 frames_in / sec, rendered / sec, mbps, rtt_ms, loss, win.nacks, win.frames_dropped, win.keyreqs,
                 frames_in ? assembly_us / 1000.0 / frames_in : 0, decoded ? dus / 1000.0 / decoded : 0,
                 rendered ? rus / 1000.0 / rendered : 0, lat_avg, lat_max, dec_late, enc_name, g_decoder_name.load(),
                 g_inputs_sent.exchange(0));
      if (connected) {
        SetTitle(std::format(L"BlinkDesk 屏幕 {} {} | {:.0f} fps {:.1f} Mbps RTT {:.1f} ms 丢包 {:.1f}% | {} / {}",
                             opt.screen_index + 1, Widen(g_host.ToString()), rendered / sec, mbps, rtt_ms, loss,
                             Widen(enc_name), Widen(g_decoder_name.load())));
      }
      // 半透明参数浮层（Ctrl+Alt+S 开关）。「帧耗时」= 重组 + 解码 + 渲染，是控制端本机处理一帧的时间
      if (D3D11Renderer* r = g_renderer.load()) {
        if (!connected) {
          r->SetOverlayText(L"正在连接…");
        } else {
          SYSTEMTIME st;
          GetLocalTime(&st);
          const double frame_ms = (frames_in ? assembly_us / 1000.0 / frames_in : 0) +
                                  (decoded ? dus / 1000.0 / decoded : 0) + (rendered ? rus / 1000.0 / rendered : 0);
          // 画面延迟 = 被控端采集 → 本机上屏；操作延迟 ≈ 输入单程（RTT/2）+ 被控端程序响应 + 画面延迟
          const std::wstring lat_txt =
              lat_avg >= 0 ? std::format(L"画面延迟 {:.0f} ms · 最大 {:.0f}", lat_avg, lat_max) : L"画面延迟 —";
          r->SetOverlayText(std::format(L"{:02}:{:02}:{:02}  屏幕 {}\nUDP 直连\n{:.0f} fps\n{:.1f} Mbps\nRTT {:.0f} ms\n"
                                        L"{}\n帧耗时 {:.1f} ms\n丢包 {:.1f}%\n{} / {}\n鼠标：{}",
                                        st.wHour, st.wMinute, st.wSecond, opt.screen_index + 1, rendered / sec, mbps,
                                        rtt_ms, lat_txt, frame_ms, loss,
                                        Widen(enc_name), Widen(g_decoder_name.load()),
                                        RelativeMouseActive() ? L"游戏模式 · Ctrl+Alt+G 退出" : L"桌面模式"));
        }
      }
      bytes = 0;
      frames_in = 0;
      assembly_us = 0;
      win = {};
      last_report = now;
    }
  }
  SendSimple(wire::MsgType::Bye);
}

// ---------------- 看门狗线程（诊断「卡死」） ----------------
// 每秒探一次窗口线程：键盘钩子和点击都在这个线程，它卡住时整个控制端「点不动」
void WatchdogLoop() {
  while (!g_quit) {
    Sleep(1000);
    if (g_quit || !g_hwnd || !IsWindow(g_hwnd)) continue;
    DWORD_PTR dummy = 0;
    uint64_t t0 = NowUs();
    if (!SendMessageTimeoutW(g_hwnd, WM_NULL, 0, 0, SMTO_NORMAL, 2000, &dummy)) {
      log::Warn("窗口线程 2 秒无响应：点击和按键都不会被处理");
    } else if (uint64_t ms = (NowUs() - t0) / 1000; ms > 100) {
      log::Warn("窗口线程响应慢：{} ms", ms);
    }
  }
}

// ---------------- 渲染线程 ----------------
void RenderLoop() {
  BoostThread();
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  D3D11Renderer renderer;
  if (!renderer.Init(g_hwnd)) {
    log::Error("渲染器初始化失败");
    PostMessageW(g_hwnd, opt.screen_index == 0 ? kMsgDisconnectAll : kMsgGroupClose, 0, 0);
    return;
  }
  g_renderer = &renderer;
  {
    std::lock_guard lk(g_toolbar_mu);
    renderer.SetToolbar(g_toolbar);
  }
  std::unique_ptr<Decoder> dec;
  int vis_w = 0, vis_h = 0;
  bool ready = false;  // 已经等到交换链空位（等到后必须 Present 一次才能再等）

  while (!g_quit) {
    // 先等交换链空出位置，再去拿帧：这样拿到的永远是最新的帧，解完立刻上屏。
    // 内部版本 23 之前是「先拿帧、解码、再等交换链」，等的那段（最多一个刷新周期，59 Hz 屏约 17 ms）里新到的帧
    // 只能排到下一轮，画面平白晚一帧（玩游戏、打字都能感到）
    if (!ready) ready = renderer.WaitReady(100);
    std::deque<VideoReceiver::Frame> batch;
    {
      std::unique_lock lk(g_q_mu);
      g_q_cv.wait_for(lk, std::chrono::milliseconds(100), [] { return !g_queue.empty() || g_quit || g_redraw; });
      g_redraw = false;
      batch.swap(g_queue);
    }
    if (batch.empty()) {
      renderer.Draw(vis_w, vis_h);  // 窗口改变大小时也要重画
      renderer.Present();
      ready = false;
      continue;
    }
    bool uploaded = false;
    uint64_t shown_capture_ts = 0;
    for (auto& f : batch) {  // 每帧都要解（P 帧依赖前一帧），但只显示最后一帧
      if (!dec) {
        dec = CreateDecoder(opt.decoder, renderer.device());
        if (!dec) {
          log::Error("没有可用的解码器");
          break;
        }
        g_decoder_name = dec->Name();
        if (!f.key) {
          g_need_key = true;
          continue;
        }
      }
      uint64_t t0 = NowUs();
      bool got = false;
      bool ok = dec->Decode(f.data.data(), f.data.size(), [&](const DecodedFrame& d) {
        got = true;
        uploaded = renderer.Upload(d) || uploaded;
      });
      g_decode_us += NowUs() - t0;
      g_decoded++;
      if (ok && !got) g_dec_no_output++;
      if (got) shown_capture_ts = f.capture_ts_us;
      if (!ok) {
        g_decode_fail++;
        log::Warn("解码失败，重建解码器并请求关键帧");
        dec.reset();
        g_need_key = true;
        break;
      }
      vis_w = f.width;
      vis_h = f.height;
    }
    if (!uploaded) continue;
    uint64_t t0 = NowUs();
    if (!ready) renderer.WaitReady(100);
    renderer.Draw(vis_w, vis_h);
    uint32_t pid = 0;
    if (g_probe.Pending(&pid)) {
      bool white = false;
      if (renderer.ReadProbe(LatencyProbe::kSampleX, LatencyProbe::kSampleY, &white)) g_probe.Observe(pid, white, NowUs());
    }
    renderer.Present();
    ready = false;
    NotifyFramePresented();  // 切标签时：新画面画好了，窗口可以露面
    const uint64_t t1 = NowUs();
    g_render_us += t1 - t0;
    g_rendered++;
    // 只算新画面：静止时被控端会拿同一帧再编码约 1 秒补清晰，那些帧带的是旧的采集时间，算进来会把
    // 「画面延迟」虚报成几百毫秒
    static uint64_t last_measured_ts = 0;
    if (g_clock_ok && shown_capture_ts && shown_capture_ts != last_measured_ts) {
      last_measured_ts = shown_capture_ts;
      const int64_t lat = static_cast<int64_t>(t1) + g_clock_off_us.load() - static_cast<int64_t>(shown_capture_ts);
      if (lat > 0 && lat < 5'000'000) {
        g_lat_sum_us += static_cast<uint64_t>(lat);
        g_lat_n++;
        uint64_t prev = g_lat_max_us.load();
        while (static_cast<uint64_t>(lat) > prev && !g_lat_max_us.compare_exchange_weak(prev, static_cast<uint64_t>(lat))) {}
      }
    }
  }
  g_renderer = nullptr;
  CoUninitialize();
}

// 分屏：主进程（第 0 块）再为第 k 块起一个控制端进程，端口 +k。挂在作业对象上，主进程退出就全关。
// virtual_no > 0：「+」加的虚拟屏，放进点「+」的那个窗口组并马上切过去
void SpawnScreen(int k, DWORD dock, int virtual_no, bool take_over) {
  static HANDLE job = [] {
    HANDLE j = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
    jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (j) SetInformationJobObject(j, JobObjectExtendedLimitInformation, &jl, sizeof(jl));
    return j;
  }();
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring cmd = std::format(L"\"{}\" {} --port {} --screen-index {} --screens {} --group {} --decoder {}", self,
                                 Widen(opt.host), opt.port + k, k, opt.screens, opt.group, Widen(opt.decoder));
  if (!opt.input) cmd += L" --no-input";
  if (virtual_no > 0) cmd += std::format(L" --dock {} --virtual-no {} --take-over", dock, virtual_no);
  else if (take_over) cmd += std::format(L" --dock {} --take-over", dock);  // 关掉的实体屏开回来
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
                     &si, &pi)) {
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    log::Info("分屏：被控端屏幕 {} 的窗口已启动（端口 {}，进程 {}{}）", k + 1, opt.port + k, pi.dwProcessId,
              virtual_no ? std::format("，虚拟屏 {}", virtual_no) : std::string());
  } else {
    log::Error("分屏：启动屏幕 {} 的窗口失败 {}", k + 1, GetLastError());
  }
}

void SpawnOtherScreens() {
  for (int k = 1; k < opt.screens; ++k) SpawnScreen(k, 0, 0);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  if (!ParseArgs(argc, argv, &opt)) return 1;
  if (opt.password.empty()) {
    wchar_t pw[128];
    if (GetEnvironmentVariableW(L"RC_PASSWORD", pw, 128) > 0) opt.password = pw;
  } else {
    SetEnvironmentVariableW(L"RC_PASSWORD", opt.password.c_str());  // 分屏的其他窗口（子进程）继承
  }
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  timeBeginPeriod(1);
  BoostProcess();
  log::Init("client", true);
  log::Info("rc-client {}（内部版本 {}）启动，目标 {}:{}", kVersionTextA, kBuild, opt.host, opt.port);

  g_host = Endpoint::Parse(opt.host, opt.port);
  if (!g_host.valid) {
    log::Error("无法解析被控端地址 {}", opt.host);
    return 2;
  }
  if (!g_sock.Bind(0)) return 3;

  SessionCallbacks cb;
  cb.input_enabled = opt.input;
  cb.send_input = SendInputMsg;
  cb.video_rect = [] {
    D3D11Renderer* r = g_renderer.load();
    return r ? r->video_rect() : RECT{};
  };
  cb.on_measure = [] {
    if (!g_probe.active()) g_probe.Start(100, 200'000);
  };
  cb.on_toggle_overlay = [] {
    if (D3D11Renderer* r = g_renderer.load()) r->ToggleOverlay();
  };
  cb.screen_label = std::format(L"屏幕 {}", opt.screen_index + 1);
  if (opt.screen_index == 0) opt.group = GetCurrentProcessId();
  cb.screen_index = opt.screen_index;
  cb.screen_count = opt.screens;
  cb.group = opt.group;
  cb.dock = opt.dock;
  cb.virtual_no = opt.virtual_no;
  cb.take_over = opt.take_over;
  if (opt.screen_index == 0) {  // 远程声音：只有第 1 块屏的进程放
    int vol = 100;
    bool muted = false;
    bool host_mute = false;
    LoadAudioSettings(&vol, &muted, &host_mute);
    g_host_mute = host_mute;
    g_audio = std::make_unique<AudioPlayer>();
    g_audio->SetVolume(vol);
    g_audio->SetMuted(muted);
    g_audio_on = !muted;
    g_audio->Start();
    log::Info("声音：音量 {}%{}{}", vol, muted ? "，静音中" : "", host_mute ? "，对方电脑不出声" : "");
    cb.on_audio = [](int v, bool m, bool hm) {
      g_audio->SetVolume(v);
      g_audio->SetMuted(m);
      if (g_audio_on.exchange(!m) != !m) g_audio_dirty = true;
      if (g_host_mute.exchange(hm) != hm) g_audio_dirty = true;
    };
    cb.on_privacy = [](bool on) {
      if (g_privacy_want.exchange(on) != on) g_privacy_dirty = true;
    };
  }
  if (opt.screen_index == 0) {
    cb.on_add_screen = [](DWORD dock, int w, int h, int hz) {
      std::lock_guard lk(g_add_mu);
      g_add_req = {dock, w, h, hz};
      g_add_want = true;
    };
    cb.on_reopen_screen = [](DWORD dock, int k) { g_screens_seen |= 1u << k;
      SpawnScreen(k, dock, 0, true); };
  }
  g_paused = opt.screen_index > 0;  // 第 2 块屏起先藏着，点到它的标签才显示、才传
  cb.on_shown = [](bool shown) {
    g_paused = !shown;
    g_redraw = true;
    g_q_cv.notify_one();
  };
  cb.set_view = [](bool fit, float px, float py) {
    if (D3D11Renderer* r = g_renderer.load()) r->SetView(fit, px, py);
    g_redraw = true;
    g_q_cv.notify_one();
  };
  cb.set_toolbar = [](const Toolbar& tb) {
    {
      std::lock_guard lk(g_toolbar_mu);
      g_toolbar = tb;
    }
    if (D3D11Renderer* r = g_renderer.load()) r->SetToolbar(tb);
  };
  g_hwnd = CreateSessionWindow(Widen(std::format("BlinkDesk - 正在连接 {}…", g_host.ToString())), opt.width,
                               opt.height, &cb, opt.screen_index == 0);
  if (opt.fullscreen && opt.screen_index == 0) ToggleFullscreen(g_hwnd);
  if (opt.screens > 1 && opt.screen_index == 0) SpawnOtherScreens();
  if (opt.screen_index == 0) g_screens_seen = (1u << opt.screens) - 1;

  if (opt.clipboard && opt.screen_index == 0)
    g_clip = std::make_unique<ClipboardSync>(
        [](wire::MsgType t, const std::vector<uint8_t>& b) { SendSimple(t, b.data(), b.size()); }, "控制端");

  // 内部版本 41：文件传输
  g_files = std::make_unique<FileService>(
      [](wire::MsgType t, const std::vector<uint8_t>& b) { SendSimple(t, b.data(), b.size()); }, "控制端");
  g_files->on_peer_result = [](uint32_t, bool ok, wire::FileFail why, uint64_t, uint32_t) {
    if (ok) return;  // 成功：底部提示里写「已传到…」就够了，不弹窗
    const wchar_t* body = L"网络断了或对方没响应，请再拖一次。";
    switch (why) {
      case wire::FileFail::WriteError: body = L"对方那边写不进去，可能没有空间或没有权限。"; break;
      case wire::FileFail::ReadError: body = L"这边的文件读不了，可能被删了或被别的程序占着。"; break;
      case wire::FileFail::Changed: body = L"传的时候文件被改了，请再拖一次。"; break;
      case wire::FileFail::HashMismatch: body = L"校验没通过，没完成的文件已删掉，请再拖一次。"; break;
      default: break;
    }
    PostMessageW(g_hwnd, kMsgShowDialog, static_cast<WPARAM>(rc::ui::Tone::Warn),
                 reinterpret_cast<LPARAM>(new DialogText{L"文件没传完", body}));
  };
  // 每块屏的进程都要能「从被控端拖文件出来」，所以都建
  g_fileclip = std::make_unique<RemoteFilesClipboard>(g_files.get());
  g_files->on_drag_list = [](std::shared_ptr<const FileList> l) {
    DWORD ui = g_hwnd ? GetWindowThreadProcessId(g_hwnd, nullptr) : 0;
    g_fileclip->StartDrag(std::move(l), ui, [](bool dragged, DWORD) {
      if (!dragged)
        PostMessageW(g_hwnd, kMsgShowDialog, static_cast<WPARAM>(rc::ui::Tone::Info),
                     reinterpret_cast<LPARAM>(new DialogText{L"文件已放进剪贴板", L"松手早了一点。到要放的文件夹里按 Ctrl+V 就行。"}));
    });
  };
  cb.on_drag_out = [](uint32_t press) {
    if (!g_host_dragout) {
      log::Info("拖出：对方版本太旧，不支持从对方拖文件出来");
      return;
    }
    wire::DragOutReqMsg m{press};
    SendSimple(wire::MsgType::DragOutReq, &m, sizeof(m));
  };
  if (g_clip) {
    g_files->on_clipboard_list = [](std::shared_ptr<const FileList> l) { g_fileclip->Put(std::move(l)); };
    g_clip->on_copy_files = [](std::vector<std::wstring> paths) {
      if (!g_files->peer_files()) return;  // 对方是旧版本，不会收文件
      std::wstring err;
      g_files->Offer(paths, wire::FilePurpose::Clipboard, 0, 0, &err);
    };
  }
  cb.overlay_button = [](POINT pt, bool click) {
    D3D11Renderer* r = g_renderer.load();
    if (!r || !g_files) return 0;
    using Hit = D3D11Renderer::SideHit;
    const Hit hit = r->HitSide(pt);
    if (hit == Hit::None) return 0;
    if (click) {
      if (hit == Hit::Handle || hit == Hit::Close) {
        g_side_open = hit == Hit::Handle;
        log::Info("文件传输侧边栏：{}", hit == Hit::Handle ? "展开" : "收起");
      } else if (hit == Hit::Cancel) {
        const int n = g_files->CancelOutgoing();
        log::Info("点了传输侧边栏上的「取消」：取消了 {} 份", n);
      }
      r->SetSide(SideFor(g_files->progress()));  // 马上换样子，不等网络线程下一轮
      g_toast_refresh = true;
      g_redraw = true;
      g_q_cv.notify_one();
    }
    return hit == Hit::Body ? 1 : 2;
  };
  cb.on_drop_files = [](std::vector<std::wstring> paths, int32_t nx, int32_t ny) {
    if (!g_files->peer_files()) {
      rc::ui::Dialog(g_hwnd, rc::ui::Tone::Warn, L"对方不能收文件", L"对方的 BlinkDesk 版本太旧，请先把对方也换成新版本。");
      return;
    }
    // 文件夹很大时列清单要一会儿，放到后台线程，别卡住窗口
    std::thread([paths = std::move(paths), nx, ny] {
      std::wstring err;
      if (!g_files->Offer(paths, wire::FilePurpose::Drop, static_cast<uint16_t>(std::clamp(nx, 0, 65535)),
                          static_cast<uint16_t>(std::clamp(ny, 0, 65535)), &err))
        PostMessageW(g_hwnd, kMsgShowDialog, static_cast<WPARAM>(rc::ui::Tone::Warn),
                     reinterpret_cast<LPARAM>(new DialogText{L"没法传这些文件", err}));
    }).detach();
  };

  std::thread net(NetLoop);
  std::thread render(RenderLoop);
  std::thread watchdog(WatchdogLoop);
  RunMessageLoop();
  g_quit = true;
  g_q_cv.notify_all();
  net.join();
  render.join();
  watchdog.join();
  if (g_audio) g_audio->Stop();
  if (g_clip) g_clip->on_copy_files = nullptr;
  g_fileclip.reset();
  g_files.reset();
  g_clip.reset();
  timeEndPeriod(1);
  log::Info("rc-client 退出");
  return 0;
}
