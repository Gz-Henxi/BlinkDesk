// M1 线上协议：UDP 裸包。两端共用这一份定义，改动必须同时升 kVersion。
// 字节序：小端（两端都是 x64 Windows，直接按内存布局收发）。
// 文档：docs/protocol.md
#pragma once
#include <cstdint>
#include <cstddef>

namespace rc::wire {

constexpr uint32_t kMagic = 0x31435252;  // 'R''R''C''1'
constexpr uint8_t kVersion = 1;
constexpr uint16_t kDefaultPort = 47800;
constexpr size_t kMaxDatagram = 1400;     // 低于常见 MTU，避免 IP 分片
constexpr size_t kMaxFragPayload = 1200;  // 单个视频分片的负载上限
// 被控端 SendInput 注入的事件带这个 dwExtraInfo；控制端据此忽略「自己注入回来」的输入（同机回环测试时防止回授）
constexpr uintptr_t kInjectedMagic = 0x52434A31;

enum class MsgType : uint8_t {
  Hello = 1,        // 控制端 → 被控端：请求开始串流
  HelloAck = 2,     // 被控端 → 控制端：接受，附屏幕信息
  VideoFrag = 3,    // 被控端 → 控制端：编码帧分片
  Nack = 4,         // 控制端 → 被控端：请求重传若干分片
  KeyframeReq = 5,  // 控制端 → 被控端：请求关键帧
  Input = 6,        // 控制端 → 被控端：键鼠事件
  Ping = 7,
  Pong = 8,
  Stats = 9,        // 控制端 → 被控端：接收统计，用于码率升降档
  Bye = 10,
  Error = 11,       // 被控端 → 控制端：拒绝或出错，附 ErrorCode
  CursorState = 12, // 被控端 → 控制端：前台程序是否隐藏/锁住了光标（游戏），控制端据此切相对鼠标
  CursorShape = 13, // 被控端 → 控制端：当前光标形状（双向箭头、I 字形、手形…），控制端显示同样的光标
  AuthChallenge = 14,  // 被控端 → 控制端：要连接密码，附随机数和设备码
  Discover = 15,       // 界面 → 被控端（可广播）：查找某个设备码的电脑
  DiscoverReply = 16,  // 被控端 → 界面：我就是，附电脑名、屏幕数
  ClipChunk = 17,      // 双向：剪贴板内容分块
  ClipAck = 18,        // 双向：收到某一块
  SecureChallenge = 19,  // 被控端 → 控制端：加密握手，附会话号、设备码、被控端的点
  Secure = 20,           // 双向：加密包，里面是一个完整的原始包（见 common/secure_channel.h）
  VideoPause = 21,       // 控制端 → 被控端：这一路画面暂时不看（标签页没选中），停发 / 恢复
  AddScreen = 22,        // 控制端 → 被控端主进程：新加一块虚拟屏（标签栏的「+」）
  AddScreenReply = 23,   // 被控端 → 控制端：加好了（附端口）或失败原因
  ScreenList = 24,       // 被控端主进程 → 控制端：现在有哪几路屏（实体 / 虚拟），变了就发、平时每 3 秒补发
  Audio = 25,            // 被控端主进程 → 控制端：一段系统声音（10 ms）
  AudioCtrl = 26,        // 控制端 → 被控端主进程：要不要声音（静音时不要，省流量），每 2 秒重发
  // 内部版本 41（protocol §16）：文件传输。有文件的一方是「源」，要文件的一方是「收方」，收方按需拉取
  FileListChunk = 27,    // 双向：源 → 收方，一份文件清单（复制的 / 拖进窗口的）分块，可靠传输同剪贴板
  FileListAck = 28,      // 双向：收到清单的某一块
  FileReq = 29,          // 双向：收方 → 源，要某个文件的一段（或要它的校验值）
  FileData = 30,         // 双向：源 → 收方，文件内容一块（≤ 1100 字节）
  FileStatus = 31,       // 双向：校验值 / 出错（源 → 收方），进度 / 完成 / 失败（收方 → 源）
  // 内部版本 46（protocol §19）：隐私屏
  PrivacyCtrl = 32,      // 控制端第 1 块屏 → 被控端主进程：要不要开隐私屏，变了马上发、平时每 2 秒补发
  PrivacyState = 33,     // 被控端主进程 → 控制端：隐私屏现在的状态（回每个 PrivacyCtrl）
  // 内部版本 50（protocol §21）：从被控端把文件拖出来
  DragOutReq = 34,       // 控制端 → 被控端：按住左键拖到远程窗口外面了，问被控端拖的是不是文件
  DragOutReply = 35,     // 被控端 → 控制端：是文件（随后发 purpose = DragOut 的清单）/ 不是 / 出错
};

// 光标形状：只传系统标准光标；程序自定义的光标一律当普通箭头
enum class CursorKind : uint8_t {
  Arrow = 0, IBeam, Wait, Cross, Hand, SizeWE, SizeNS, SizeNWSE, SizeNESW, SizeAll, No, AppStarting, Help, UpArrow,
};

enum class ErrorCode : uint16_t {
  Ok = 0,
  VersionMismatch = 1,
  Busy = 2,             // 已有另一个控制端在连
  CaptureFailed = 3,
  EncoderFailed = 4,
  Internal = 5,
  AuthFailed = 6,       // 连接密码不对
  AuthLocked = 7,       // 密码错太多次，暂时锁定
  NeedUpgrade = 8,      // 对方版本太旧，不支持加密连接
  NotAllowed = 9,       // 来自公网地址，被控端设了只接受局域网和组网工具（host.ini only_local=1）
  Kicked = 10,          // 被控端那边的人点了侧边栏上的「断开」：控制端关掉、不再自动重连
};

enum class Codec : uint8_t { H264 = 1 };

#pragma pack(push, 1)

struct Header {
  uint32_t magic;
  uint8_t version;
  MsgType type;
  uint16_t flags;
  uint32_t seq;          // 发送方的包序号（视频分片用于 NACK；其他消息仅作调试）
  uint64_t send_ts_us;   // 发送方本地时钟，只在同一端内比较
};
static_assert(sizeof(Header) == 20);

constexpr uint16_t kHelloFlagClipboard = 1;  // 控制端要同步剪贴板
constexpr uint16_t kHelloFlagSecure = 2;     // 控制端支持加密握手，Hello 后面带的是 HelloAuth2
constexpr uint16_t kHelloFlagAudio = 4;      // 控制端要声音
constexpr uint16_t kHelloFlagFiles = 8;      // 控制端会传文件

struct HelloMsg {
  uint32_t client_build;
  uint16_t want_fps;        // 0 = 被控端默认
  uint16_t flags;           // kHelloFlag*
  uint32_t want_bitrate_kbps;  // 0 = 被控端默认
};

struct HelloAckMsg {
  uint16_t width;
  uint16_t height;
  uint16_t fps;
  Codec codec;
  uint8_t encoder_kind;     // EncoderKind，仅用于日志显示
  uint32_t bitrate_kbps;
  // 这一路屏幕在被控端虚拟桌面上的位置（像素）。旧被控端不带，控制端按长度判断
  int32_t screen_left;
  int32_t screen_top;
  int32_t screen_right;
  int32_t screen_bottom;
};
constexpr size_t kHelloAckV1Size = 12;  // 不带屏幕位置的旧长度
static_assert(sizeof(HelloAckMsg) == kHelloAckV1Size + 16);
// HelloAckMsg 后面再追加这一段（旧控制端按长度只读前面）：被控端的内部版本号和能力
constexpr uint16_t kHostFlagFiles = 1;     // 被控端会传文件
constexpr uint16_t kHostFlagInputSeq = 2;  // 被控端认 InputMsg 的序号、会去重：控制端可以把按键 / 按钮重发几遍
constexpr uint16_t kHostFlagDragOut = 4;  // 被控端能把拖着的文件交给控制端
struct HelloAckExt {
  uint32_t host_build;
  uint16_t host_flags;  // kHostFlag*
  uint16_t reserved;
};
static_assert(sizeof(HelloAckExt) == 8);

constexpr uint8_t kFrameFlagKey = 0x01;

struct VideoFragHdr {
  uint32_t frame_id;
  uint16_t frag_idx;
  uint16_t frag_cnt;
  uint32_t frame_size;      // 整帧字节数
  uint64_t capture_ts_us;   // 被控端时钟
  uint8_t frame_flags;
  Codec codec;
  uint8_t encoder_kind;     // EncoderKind（1 NVENC / 2 OpenH264），供控制端显示
  uint16_t width;
  uint16_t height;
};
// 紧随其后是分片负载

constexpr size_t kMaxNackSeqs = 200;
struct NackMsg {
  uint16_t count;
  // 后跟 count 个 uint32_t 包序号
};

struct StatsMsg {
  uint32_t window_ms;
  uint32_t packets_received;
  uint32_t packets_lost;        // NACK 之后仍未收回
  uint32_t frames_decoded;
  uint32_t frames_dropped;
  uint32_t nacks_sent;
};
// StatsMsg 后面追加排队延迟。旧被控端只读 StatsMsg，多出来的字节忽略；旧控制端不带，被控端照旧只看丢包。
// 实机：码率涨到 100 Mbps 时线路不丢包、只排队，往返从 6 ms 涨到 100～240 ms，画面延迟跟着飙
struct StatsDelayExt {
  uint32_t rtt_max_us;   // 这个统计窗口里最大的一次往返
  uint32_t rtt_base_us;  // 最近 10 秒最小的往返（线路空闲时的底数）
};

enum class InputKind : uint8_t {
  KeyDown = 1,
  KeyUp = 2,
  MouseMoveAbs = 3,   // x/y 为 0..65535 归一化到被采集屏幕
  MouseMoveRel = 4,   // x/y 为相对位移（鼠标原始计数）：游戏模式，被控端光标被隐藏/锁住时用
  MouseButton = 5,    // button + down
  MouseWheel = 6,     // delta 为 WHEEL_DELTA 倍数；horizontal 标记横向
  Probe = 7,          // 延迟探针：probe_id
  ReleaseAll = 8,     // 控制端失焦时释放所有按键
  MouseMoveVirt = 9,  // x/y 为被控端虚拟桌面像素坐标：分屏时拖动跨到另一块屏的窗口里用
};

enum class MouseBtn : uint8_t { Left = 1, Right = 2, Middle = 3, X1 = 4, X2 = 5 };

struct InputMsg {
  InputKind kind;
  uint8_t flags;        // 键盘：bit0 = 扩展键；滚轮：bit0 = 横向；按钮：bit0 = 按下
  uint16_t scancode;    // 键盘扫描码
  int32_t x;
  int32_t y;
  MouseBtn button;
  // 被控端带 kHostFlagInputSeq 时，按键 / 按钮 / 滚轮 / ReleaseAll 带序号、发 3 遍（丢包时也能到）。
  // reserved[0..1] = 序号（小端 uint16），reserved[2] bit0 = 带序号。被控端只执行比上一个大的序号（重复的、迟到的都丢掉）。
  // 旧版两端都不看 reserved：不带序号、只发一遍，跟以前一样
  uint8_t reserved[3];
  int32_t delta;
  uint32_t probe_id;
};

struct ErrorMsg {
  ErrorCode code;
};

struct CursorShapeMsg {
  CursorKind kind;
  uint8_t reserved[3];
};

struct CursorStateMsg {
  uint8_t captured;     // 1 = 前台程序隐藏或锁住了光标（游戏），控制端应发相对位移
  uint8_t reserved[3];
};

// Pong 的消息体：被控端回包时的本地时钟。控制端据此估算两边时钟差，
// 算出「被控端采集 → 控制端上屏」的画面延迟。旧被控端的 Pong 没有消息体
struct PongMsg {
  uint64_t host_now_us;
};

// ---- 设备码 + 连接密码----
// 控制端的 Hello 后面追加 HelloAuth：回答被控端最近一次 AuthChallenge。旧被控端只看 HelloMsg，多出来的字节忽略
struct HelloAuth {
  uint8_t nonce[16];  // 被控端给的随机数（原样带回）
  uint8_t proof[32];  // HMAC-SHA256(SHA256("rc-auth-v1:<设备码>:<密码>"), nonce)
};

struct AuthChallengeMsg {
  uint8_t nonce[16];
  uint32_t device_id;  // 控制端按地址连接时不知道设备码，靠这里拿到再算 key
};

// ---- 加密握手：CPace，见 common/secure_channel.h ----
struct SecureChallengeMsg {
  uint8_t sid[16];     // 会话号（被控端随机）
  uint32_t device_id;
  uint8_t point[32];   // 被控端的点 Yb
};
static_assert(sizeof(SecureChallengeMsg) == 52);

// 控制端的 Hello 后面追加（flags 带 kHelloFlagSecure）
struct HelloAuth2 {
  uint8_t sid[16];      // 原样带回
  uint8_t point[32];    // 控制端的点 Ya
  uint8_t confirm[32];  // 由会话密钥派生，证明控制端知道密码
};
static_assert(sizeof(HelloAuth2) == 80);

// 控制端一个窗口、每块屏一个标签，只看当前那块。没选中的那路发 paused=1，被控端停止采集编码；
// 每秒重发一次（丢了也能补上）。旧被控端不认识这个消息，照常发（只是不省流量）
struct VideoPauseMsg {
  uint8_t paused;
  uint8_t reserved[3];
};

// 标签栏「+」新加一块虚拟屏。只有被控端主进程（第 1 块屏那一路）处理；
// 加好后由一个新的被控端子进程串流它，端口 = 第 1 块屏端口 + index
struct AddScreenMsg {
  uint32_t request_id;  // 控制端每次点「+」加一，回复原样带回（重发不重复加）
  uint16_t width, height, hz;
  uint16_t reserved;
};
static_assert(sizeof(AddScreenMsg) == 12);

enum class AddScreenStatus : uint8_t {
  Ok = 0,
  Busy = 1,         // 上一块还在加
  NoDriver = 2,     // 被控端没装虚拟屏驱动（Parsec VDD）或权限不够
  Failed = 3,       // 驱动加了但系统没识别出来 / 子进程起不来
  TooMany = 4,      // 屏幕数已到上限（8 块）
  NotMain = 5,      // 发给了子进程（不该发生）
};

struct AddScreenReplyMsg {
  uint32_t request_id;
  AddScreenStatus status;
  uint8_t index;   // 新屏是第几路（0 起），端口 = 第 1 块屏端口 + index
  uint16_t reserved;
};
static_assert(sizeof(AddScreenReplyMsg) == 8);

// 被控端主进程定期重新数显示器，新接上的实体屏马上开一路（子进程），把整张表发给控制端。
// 控制端据此「默认打开全部屏」，「+」菜单也按这张表列出没打开的实体屏。旧控制端不认识，忽略
enum class ScreenKind : uint8_t { Physical = 0, Virtual = 1 };
struct ScreenEntry {
  uint8_t index;      // 第几路（0 起），端口 = 第 1 块屏端口 + index
  ScreenKind kind;
  uint8_t alive;      // 1 = 这一路的被控端进程在跑
  uint8_t reserved;
  int32_t left, top, right, bottom;  // 在被控端虚拟桌面上的位置
};
static_assert(sizeof(ScreenEntry) == 20);
constexpr int kMaxScreens = 8;
struct ScreenListHdr {
  uint8_t count;      // 后面跟 count 个 ScreenEntry
  uint8_t reserved[3];
};

// ---- 远程声音----
// 被控端主进程用 WASAPI 回环采集默认播放设备，统一成 48 kHz 双声道 16 位，每 10 ms 一包，
// 用自己的无损压缩（common/audio_codec.h）编码；压不下去就原样发 16 位 PCM。走现有加密通道
enum class AudioCodec : uint8_t { Pcm16 = 1, Lossless = 2 };
constexpr uint32_t kAudioRate = 48000;
constexpr int kAudioChannels = 2;
constexpr int kAudioFrameSamples = 480;  // 每声道样本数（10 ms）
struct AudioHdr {
  uint32_t frame_no;   // 连续编号：控制端据此发现丢包
  AudioCodec codec;
  uint8_t channels;
  uint16_t samples;    // 每声道样本数
  uint32_t rate;
};
static_assert(sizeof(AudioHdr) == 12);
// 紧随其后是编码后的数据

struct AudioCtrlMsg {
  uint8_t on;          // 1 = 要声音；0 = 不要（静音中）
  uint8_t host_mute;   // 1 = 被控电脑自己别出声（控制端照样听）。旧被控端当保留字节不看
  uint8_t reserved[2];
};

// 隐私屏
struct PrivacyCtrlMsg {
  uint8_t on;          // 1 = 要开；0 = 关
  uint8_t reserved[3];
};
enum class PrivacyStatus : uint8_t { Off = 0, On = 1, Unsupported = 2, Failed = 3 };  // 2：Windows 太旧（要 Win10 2004 起）
struct PrivacyStateMsg {
  PrivacyStatus state;
  uint8_t reserved[3];
};

// 从被控端拖文件出来。press = 控制端这一下按键的编号（每次按下 +1），回复原样带回
struct DragOutReqMsg {
  uint32_t press;
};
enum class DragOutResult : uint8_t { NotFiles = 0, Files = 1, Failed = 2 };
struct DragOutReplyMsg {
  uint32_t press;
  uint32_t list_id;      // Files 时：随后那份清单的号
  DragOutResult result;
  uint8_t reserved[3];
};

struct DiscoverMsg {
  uint32_t device_id;  // 0 = 不管设备码，谁收到都回（按地址探测时用）
};

struct DiscoverReplyMsg {
  uint32_t device_id;
  uint16_t port;       // 第一块屏的端口，其余 +1、+2…
  uint8_t screens;     // 要串流的屏幕数
  uint8_t reserved;
  uint32_t host_build;
  wchar_t name[32];    // 电脑名
};
static_assert(sizeof(DiscoverReplyMsg) == 76);

// ---- 剪贴板同步----
enum class ClipFormat : uint8_t { Text = 1, Png = 2 };  // Text：UTF-8；Png：图片（PNG 文件内容）
constexpr size_t kClipChunkPayload = 1100;

struct ClipChunkHdr {
  uint32_t xfer_id;    // 每次复制一个新 id；收到新 id 就丢掉旧的
  uint32_t total;      // 内容总字节数
  uint16_t idx;
  uint16_t count;
  ClipFormat format;
  uint8_t reserved[3];
};
static_assert(sizeof(ClipChunkHdr) == 16);
// 紧随其后是这一块的内容（最后一块可能不满）

struct ClipAckMsg {
  uint32_t xfer_id;
  uint16_t idx;
  uint16_t reserved;
};

// ---- 文件传输----
// 清单走 FileListChunk / FileListAck，分块和确认与剪贴板完全一样（ClipChunkHdr / ClipAckMsg，format 固定 Files）。
// 清单内容 = FileListHdr + count × (FileEntryHdr + UTF-8 相对路径)
constexpr ClipFormat kClipFormatFiles = static_cast<ClipFormat>(3);
enum class FilePurpose : uint8_t { Clipboard = 1, Drop = 2, DragOut = 3 };  // 3：从被控端拖出来的
constexpr size_t kFileChunkPayload = 1100;      // 一个 FileData 最多带的字节；收方请求的 offset 必须是它的整数倍
constexpr uint32_t kFileMaxReq = 66000;         // 一个 FileReq 最多要多少字节（60 块）
constexpr uint32_t kFileMaxEntries = 20000;     // 一份清单最多多少项（文件 + 文件夹）
constexpr size_t kFileMaxListBytes = 4u << 20;  // 清单本身最大 4 MB
constexpr size_t kFileMaxName = 259;            // 相对路径最长（UTF-16 字符数，资源管理器粘贴的限制）

struct FileListHdr {
  uint32_t list_id;     // 源这边唯一；FileReq / FileData / FileStatus 都带它
  FilePurpose purpose;
  uint8_t reserved[3];
  uint16_t drop_x;      // Drop：落点在那一路画面里的位置，0..65535（同 Input 的绝对坐标）
  uint16_t drop_y;
  uint32_t count;
  uint64_t total_bytes;
};
static_assert(sizeof(FileListHdr) == 24);

constexpr uint32_t kFileAttrDir = 0x10;  // 同 FILE_ATTRIBUTE_DIRECTORY
struct FileEntryHdr {
  uint64_t size;
  uint64_t mtime;       // FILETIME（100 ns，UTC）
  uint32_t attrs;       // Windows 文件属性；含 kFileAttrDir 的是文件夹（size = 0，排在它里面的东西之前）
  uint16_t name_len;    // 后面 UTF-8 相对路径的字节数，分隔符是反斜杠
  uint16_t reserved;
};
static_assert(sizeof(FileEntryHdr) == 24);

enum class FileReqKind : uint8_t { Data = 0, Hash = 1 };
struct FileReqMsg {
  uint32_t list_id;
  uint32_t file_idx;
  uint64_t offset;      // Data：kFileChunkPayload 的整数倍
  uint32_t length;      // Data：≤ kFileMaxReq
  uint32_t req_id;
  uint32_t rate_kbps;   // 源发这一段时的限速（收方按线路情况调）
  FileReqKind kind;
  uint8_t reserved[3];
};
static_assert(sizeof(FileReqMsg) == 32);

struct FileDataHdr {
  uint32_t list_id;
  uint32_t file_idx;
  uint64_t offset;
  uint32_t req_id;
};
static_assert(sizeof(FileDataHdr) == 20);
// 紧随其后是内容：min(kFileChunkPayload, 文件大小 - offset) 字节

enum class FileCode : uint8_t {
  HashOk = 0,      // 源 → 收方：value = 文件大小，hash = BLAKE2b-256
  ReadError = 1,   // 源 → 收方：读不了（被删、没权限）
  Changed = 2,     // 源 → 收方：文件在复制之后被改了（大小 / 修改时间变了）
  Gone = 3,        // 源 → 收方：清单已经不在了（源那边重启或清单太旧）
  Canceled = 4,    // 源 → 收方：源那边点了「取消」。旧收方不认识，下一次要数据时会收到 Gone
  Progress = 10,   // 收方 → 源：这份清单已经收了 value 字节（每 0.5 秒）
  Done = 11,       // 收方 → 源：全部收好、校验通过；value = 总字节
  Failed = 12,     // 收方 → 源：失败；value = FileFail
};
enum class FileFail : uint8_t { None = 0, Network = 1, ReadError = 2, Changed = 3, HashMismatch = 4, WriteError = 5, Gone = 6, Canceled = 7 };
constexpr uint32_t kFileWholeList = 0xFFFFFFFFu;
struct FileStatusMsg {
  uint32_t list_id;
  uint32_t file_idx;    // 整份清单的状态用 kFileWholeList
  FileCode code;
  uint8_t reserved[3];
  uint64_t value;
  uint8_t hash[32];
};
static_assert(sizeof(FileStatusMsg) == 52);

#pragma pack(pop)

inline bool ValidHeader(const void* data, size_t len) {
  if (len < sizeof(Header)) return false;
  auto* h = static_cast<const Header*>(data);
  return h->magic == kMagic && h->version == kVersion;
}

}  // namespace rc::wire
