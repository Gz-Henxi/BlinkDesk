# 协议定义（protocol.md）

> 唯一的代码定义在 `protocol/rc_wire.h`，本文是它的说明。两端必须一致；改动线上格式要同时升 `kVersion`。
> 当前版本：**kVersion = 1**（UDP，自定义二进制包；连上后逐包加密，见第 11 节）。各功能从哪个内部版本号（`common/version.h` 的 `kInternalBuild`）起支持，见各节标题。

## 1. 传输

- UDP，被控端默认监听 **47800**，控制端用随机端口。
- 每个数据报不超过 1400 字节（避开 IP 分片）；视频分片负载上限 1200 字节。
- 字节序：小端，结构体按 1 字节对齐（`#pragma pack(1)`）。

## 2. 公共包头（20 字节）

| 字段 | 类型 | 说明 |
|---|---|---|
| magic | u32 | `0x31435252`（"RRC1"） |
| version | u8 | 1 |
| type | u8 | 消息类型，见 §3 |
| flags | u16 | 保留 |
| seq | u32 | 发送方包序号。视频分片的 seq 连续递增，供 NACK 使用；重传沿用原 seq |
| send_ts_us | u64 | 发送方本地单调时钟（微秒），只在同一端内比较；Pong 原样带回 Ping 的值用于算 RTT |

## 3. 消息

| type | 名称 | 方向 | 消息体 |
|---|---|---|---|
| 1 | Hello | 控 → 被 | `HelloMsg`：客户端内部版本号、期望帧率/码率（0 = 默认）。未连上时每 500 ms 重发 |
| 2 | HelloAck | 被 → 控 | `HelloAckMsg`：宽、高、帧率、编码格式、编码器种类、码率 |
| 3 | VideoFrag | 被 → 控 | `VideoFragHdr` + 负载：帧号、分片号/总数、整帧长度、采集时间、关键帧标记、编码格式、编码器种类、宽高 |
| 4 | Nack | 控 → 被 | `NackMsg{count}` + count 个 u32 seq（一次最多 200 个） |
| 5 | KeyframeReq | 控 → 被 | 无 |
| 6 | Input | 控 → 被 | `InputMsg`，见 §4 |
| 7 / 8 | Ping / Pong | 控 ↔ 被 | 无；每秒一次 |
| 9 | Stats | 控 → 被 | `StatsMsg`：窗口内收到包数、最终丢失包数、交付/丢弃帧数、NACK 数；每 500 ms 一次，被控端据此升降码率 |
| 10 | Bye | 控 → 被 | 无 |
| 11 | Error | 被 → 控 | `ErrorMsg{code}`：1 版本不符 / 2 忙（已有控制端）/ 3 采集失败 / 4 编码失败 / 5 内部错误 |

## 4. 输入事件（InputMsg，24 字节）

| kind | 含义 | 用到的字段 |
|---|---|---|
| 1 / 2 | 键按下 / 抬起 | `scancode`（扫描码），`flags` bit0 = 扩展键 |
| 3 | 鼠标绝对移动 | `x`、`y`：0..65535，归一化到**被采集的那块屏幕** |
| 4 | 鼠标相对移动 | `x`、`y`：像素位移（M2 游戏模式用） |
| 5 | 鼠标按钮 | `button`（1 左 2 右 3 中 4 X1 5 X2），`flags` bit0 = 按下 |
| 6 | 滚轮 | `delta`（WHEEL_DELTA 的倍数），`flags` bit0 = 横向 |
| 7 | 延迟探针 | `probe_id`：被控端把探针色块设为 id 奇数白 / 偶数黑 |
| 8 | 全部松开 | 控制端失焦时发送，被控端松开所有按住的键和按钮 |

## 5. 可靠性规则

- **NACK**：接收端发现 seq 缺口后等 3 ms（容忍乱序）再请求，之后每 20 ms 重发，最多 5 次，仍未收到记为丢失。
- **按序交付**：只交付完整帧，且按帧号顺序。队头帧卡住 120 ms 就丢弃，跳到后面第一个完整关键帧；没有关键帧就进入「等关键帧」状态，期间的 P 帧全部丢弃，并每 300 ms 请求一次关键帧。
- **编码**：H.264 Annex-B，无 B 帧，无周期性 IDR（只在连接开始、请求时出关键帧），每个 IDR 都带 SPS/PPS。
- **限速**：令牌桶，默认 200 Mbps、桶容量 64 KB；重传不限速。
- **码率**：每个 Stats 窗口内最终丢包率 > 2% 降到 85%，连续约 2 秒 < 0.5% 回升 5%，范围 300 ~ 8100 kbps（FR-204 起点值）。
- **会话**：被控端同一时间只接受一个控制端；5 秒收不到对端任何包即视为断开。

## 6. 补充（内部版本 7 起）

| type | 名称 | 方向 | 消息体 |
|---|---|---|---|
| 12 | CursorState | 被 → 控 | `CursorStateMsg{captured, reserved[3]}`：前台程序锁住光标（ClipCursor 小于虚拟桌面），或隐藏光标且窗口盖满被采集屏幕时 captured=1。状态连续 300 ms 一致才切换；变化时立即发，之后每 2 秒重发一次 |

- captured=1 时控制端进入游戏模式：本机光标隐藏并锁在窗口客户区，用 Raw Input 读鼠标原始计数，以 `Input kind=4 MouseMoveRel` 发送；按钮事件不再附带绝对位置。Ctrl+Alt+Shift+G 手动翻转模式，被控端状态一变恢复自动。
- 旧控制端收到 12 会忽略（未知类型走 default），所以不升 kVersion。

## 7. 补充（内部版本 10 起）

- `HelloAckMsg` 末尾追加 `screen_left/top/right/bottom`（int32）：这一路屏幕在被控端虚拟桌面上的位置。旧长度 12 字节（`kHelloAckV1Size`），控制端按长度判断有没有。
- `InputKind 9 MouseMoveVirt`：x/y 为被控端虚拟桌面像素。分屏时按住拖动，本机光标跑到另一块屏的窗口上，控制端用对方窗口的映射换算后经当前连接发出。
- 控制端每个分屏窗口把被控端屏幕位置和自己画面的本机屏幕坐标挂在窗口属性 `rc.sl/st/sr/sb`、`rc.vl/vt/vr/vb` 上，供兄弟窗口读取。

## 8. 补充（内部版本 17 起）

| type | 名称 | 方向 | 消息体 |
|---|---|---|---|
| 13 | CursorShape | 被 → 控 | `CursorShapeMsg{kind, reserved[3]}`：被控端当前光标是哪种系统标准光标（`CursorKind`：箭头、I 字形、等待、十字、手形、左右/上下/两种斜向缩放、移动、禁止、后台忙、帮助、上箭头）。约 20 ms 检测一次，变化时立即发、平时每秒补发；程序自定义的光标按箭头。控制端在画面上显示同样的系统光标 |

## 9. 设备码 + 连接密码（内部版本 26 起）

| type | 名称 | 方向 | 消息体 |
|---|---|---|---|
| 14 | AuthChallenge | 被 → 控 | `AuthChallengeMsg{nonce[16], device_id}`：收到不带（或答错随机数的）Hello 时发。同一地址 2 秒内重复的 Hello 发同一个随机数；随机数用过一次就作废 |
| 15 | Discover | 界面 → 被 | `DiscoverMsg{device_id}`：查找设备码，发往各网段广播地址、255.255.255.255、Tailscale 各台和上次找到的地址（端口 47800）。device_id=0 表示谁收到都回（按地址探测时用） |
| 16 | DiscoverReply | 被 → 界面 | `DiscoverReplyMsg{device_id, port, screens, reserved, host_build, name[32]}`（76 字节）：设备码对得上才回；不管有没有人在连都回 |

- Hello 后面可追加 `HelloAuth{nonce[16], proof[32]}`：proof = HMAC-SHA256(key, nonce)，key = SHA256(UTF-8 "rc-auth-v1:<设备码十进制>:<小写密码>")。旧被控端只读 `HelloMsg`，多出的字节忽略。
- 被控端（内部版本 26 起）对新连接一律要验证：答对 → HelloAck；答错 → `Error{6 AuthFailed}`；同一 IP 1 分钟内错 5 次锁 1 分钟，期间回 `Error{7 AuthLocked}`。已在连的控制端重发 Hello 不再验证；超时断开后重连要重新验证。
- 分屏时每一路（每个端口、每个子进程）各自验证，用的是同一份设备码和密码（`%ProgramData%\RemoteControl\host.ini`）。
- 旧控制端（内部版本 ≤ 25）连新被控端：收到 AuthChallenge 不认识，一直连不上；两台要一起升级。

## 10. 剪贴板同步（内部版本 27 起）

| type | 名称 | 方向 | 消息体 |
|---|---|---|---|
| 17 | ClipChunk | 双向 | `ClipChunkHdr{xfer_id, total, idx, count, format, reserved[3]}`（16 字节）+ 这一块内容（每块 1100 字节，最后一块可不满；内容为空时 count=1、无内容）。format：1 文字（UTF-8，total ≤ 4 MB）、2 图片（PNG，total ≤ 32 MB）。count 必须等于 ⌈total/1100⌉（至少 1），块长必须对得上，否则丢弃 |
| 18 | ClipAck | 双向 | `ClipAckMsg{xfer_id, idx, reserved}`：每收到一块（含重复块）都回 |

- `HelloMsg` 原 `reserved` 字段改名 `flags`：bit0 = `kHelloFlagClipboard`（控制端要同步剪贴板）。被控端只向带了这个标志的控制端发剪贴板。内部版本 ≤ 26 的控制端恒为 0。
- 发送方：同时最多 64 块未确认；单块 300 ms 未确认重发；20 秒没有新确认放弃。新内容用新的 xfer_id（递增，初值取本机毫秒时钟）并顶掉旧的。
- 接收方：xfer_id 比正在收的新（按 32 位回绕比较）才重置；正在收的 2 秒没有新块时任何新编号都接受。收齐后写进本机剪贴板。
- 只在已连接的控制端与被控端之间收发（被控端在 `is_peer` 之后处理）。

## 11. 加密握手 + 逐包加密（内部版本 28 起）

| type | 名称 | 方向 | 消息体 |
|---|---|---|---|
| 19 | SecureChallenge | 被 → 控（明文） | `SecureChallengeMsg{sid[16], device_id, point[32]}`（52 字节）：收到不带（或会话号对不上的）HelloAuth2 时发。同一地址 2 秒内重复的 Hello 发同一个；会话号只能用一次 |
| 20 | Secure | 双向 | `Header{type=20, flags=0, seq=0, send_ts=0}` + `uint64 计数器` + 密文 + `mac[16]`。密文解开是一个完整的原始包（原 Header + 消息体）。AEAD = XChaCha20-Poly1305，附加数据 = 外层 Header + 计数器（28 字节），nonce = 计数器小端 8 字节 + 16 个 0 |

- `HelloMsg.flags` bit1 = `kHelloFlagSecure`：内部版本 28 起恒带。之后追加 `HelloAuth2{sid[16], point[32], confirm[32]}`（80 字节）。被控端对不带 kHelloFlagSecure 或 client_build < 28 的 Hello 回 `Error{8 NeedUpgrade}`。
- 钥匙：见 `common/secure_channel.cpp`。c2h 加密控制端 → 被控端，h2c 反之。
- 握手成功后，除 Hello（只走明文）、Discover 外，所有消息（HelloAck、VideoFrag、Nack、KeyframeReq、Input、Ping、Pong、Stats、Bye、Cursor*、Clip*）都只走 Secure。明文的这些消息一律丢弃。控制端只在未连上时收明文 SecureChallenge、AuthChallenge（旧被控端，提示升级）、Error。
- 新错误码：`8 NeedUpgrade`（对方太旧）、`9 NotAllowed`（公网地址，被控端默认只接受内网 / Tailscale）。
- 内部版本 26、27 的 AuthChallenge（14）/ HelloAuth 不再使用，类型号保留。

## 12. 在线检测（内部版本 29 起）
- 没有新消息。界面查在线用的就是 Discover（device_id=0，谁收到都回）/ DiscoverReply；被控端只回局域网 / 本机 / Tailscale 地址来的查找（内部版本 28 起）。
- DiscoverReply.host_build < 28 时界面直接提示对方版本旧，不再去连。

## 13. VideoPause（内部版本 30 起）
- 新消息 VideoPause = 21（控制端 → 被控端，加密），体 VideoPauseMsg { uint8 paused; uint8 reserved[3]; }。
- paused=1：被控端这一路停止采集编码、不发 VideoFrag（Ping/Pong、剪贴板照常）；控制端暂停期间每秒重发一次。paused=0：恢复并出关键帧（控制端同时再发一个 KeyframeReq）。
- 每次新连接被控端都重置为不暂停，控制端在收到 HelloAck 后按自己当前状态重新发。
- 暂停期间被控端忽略 Stats（不据此调码率）；任何时候统计窗口少于 20 个包也忽略。

## 14. AddScreen / AddScreenReply（内部版本 33 起）
- AddScreen = 22（控制端 → 被控端主进程，加密），体 AddScreenMsg { uint32 request_id; uint16 width; uint16 height; uint16 hz; uint16 reserved; }（12 字节）。width/height/hz 是控制端那个窗口所在显示器的分辨率和刷新率，被控端按它建虚拟屏。
- AddScreenReply = 23（被控端 → 控制端，加密），体 AddScreenReplyMsg { uint32 request_id; uint8 status; uint8 index; uint16 reserved; }（8 字节）。status：0 Ok、1 Busy（上一个还在加）、2 NoDriver（没装 Parsec 虚拟屏驱动或打不开）、3 Failed、4 TooMany（被控端已有 8 路画面）、5 NotMain（发给了 --child 子进程）。Ok 时 index = 新屏的序号 k，它的被控端子进程监听 基础端口 + k。
- 控制端在拿到回复前每秒重发一次同一个 request_id，25 秒没回就算失败；被控端对同一个 request_id 只处理一次（结果缓存，重发时原样再回）。
- 被控端在断开（DropPeer）时删掉这次连接里加的虚拟屏，并结束对应子进程。

## 15. ScreenList / Audio / AudioCtrl（内部版本 40 起）
- 新 Hello 标志 `kHelloFlagAudio = 4`：控制端能放声音（屏幕 1 那个进程才带）。被控端只对带这个标志的控制端采集、发送声音；旧控制端不带，就不发。
- ScreenList = 24（被控端主进程 → 控制端，加密）：体 = ScreenListHdr { uint8 count; uint8 reserved[3]; } + count × ScreenEntry { uint8 index; uint8 kind（0 Physical 物理屏 / 1 Virtual 虚拟屏）; uint8 alive（子进程在跑）; uint8 reserved; int32 left, top, right, bottom; }（每条 20 字节）。count ≤ kMaxScreens = 8。表有变化立即发，平时每 3 秒发一次；新连接后第一次 RecvLoop 就发。index = k 的那一路监听 基础端口 + k。
- 控制端屏幕 1 收到后：对方 alive 的物理屏自己没开过的就自动开；物理屏掩码供「+」菜单使用。旧控制端不认识，直接丢弃。
- Audio = 25（被控端主进程 → 控制端，加密）：体 = AudioHdr { uint32 frame_no; uint8 codec; uint8 channels; uint16 samples; uint32 rate; }（12 字节）+ 数据。rate 固定 kAudioRate = 48000，channels = 2，samples 通常 480（10 ms），单包太大时拆成两包各 240。frame_no 每包加 1，控制端据此判断丢包（差 1～5 包补静音，差 ≥ 1000 视为对方重启、重新对齐）。
- codec：1 = Pcm16（交错双声道小端 int16 原样）；2 = Lossless（见下）。以后加 Opus 就用新值，旧控制端遇到不认识的 codec 丢包即可。
- Lossless 格式：前 3 字节 = [阶数（mid 低 2 位 | side 阶数 <<2），Rice 参数 kMid，Rice 参数 kSide]，后面是 MSB 先的比特流：先 samples 个 mid 残差，再 samples 个 side 残差。mid = (L+R)>>1，side = L−R；还原 L/R 时 m = (mid<<1) | (side&1)。预测器阶数 0～2（0：x；1：x−x₁；2：x−2x₁+x₂）。残差先 zigzag 再 Rice：商 q < 24 时 q 个 1 + 一个 0 + k 位余数；q ≥ 24 时 24 个 1 + 26 位原值（逃逸）。压不小就改发 Pcm16。
- AudioCtrl = 26（控制端 → 被控端主进程，加密）：体 AudioCtrlMsg { uint8 on; uint8 reserved[3]; }。on=0 静音（被控端停采集），on=1 要声音。变化时立即发，平时每 2 秒发一次。每次新连接被控端默认 on=1。

## 16. 文件传输 FileListChunk / FileListAck / FileReq / FileData / FileStatus（内部版本 41 起）
- 双向：控制端和被控端都可以是「源」（有文件的一方）或「收方」。全部走加密通道（被控端 `SendSealed`、控制端 `SendSimple`），只处理已认证对方的包。多屏时每一路各自一套，互不相干。
- 能力协商：
  - 控制端 Hello 的 flags 加 `kHelloFlagFiles = 8`。
  - 被控端 HelloAck 在 `HelloAckMsg` 后面追加 `HelloAckExt { uint32 host_build; uint16 host_flags; uint16 reserved; }`（8 字节），`host_flags` 里 `kHostFlagFiles = 1` 表示会收发文件。旧控制端只看前面的长度，忽略多出的字节；旧被控端没有这段 → 控制端认为对方不能收文件。
  - 只有双方都支持时才发清单。
- FileListChunk = 27 / FileListAck = 28（双向，源 → 收方 / 收方 → 源）：一份清单，分块、确认、重发与剪贴板（§10 ClipChunk / ClipAck）完全相同，复用 `ClipChunkHdr` / `ClipAckMsg`，format 固定 `kClipFormatFiles = 3`，只是消息类型不同（两边互不干扰）。清单整体最大 `kFileMaxListBytes = 4 MB`。
  - 清单内容 = `FileListHdr { uint32 list_id; uint8 purpose（1 Clipboard 复制 / 2 Drop 拖进窗口）; uint8 reserved[3]; uint16 drop_x, drop_y（Drop：落点在那一路画面中的位置，0..65535）; uint32 count; uint64 total_bytes; }`（24 字节）+ count × [ `FileEntryHdr { uint64 size; uint64 mtime（FILETIME，UTC）; uint32 attrs; uint16 name_len; uint16 reserved; }`（24 字节）+ name_len 字节 UTF-8 相对路径（反斜杠分隔） ]。
  - 规则（收方检查，不合格整份丢弃）：count ≤ `kFileMaxEntries = 20000`；路径非空、≤ `kFileMaxName = 259` 个 UTF-16 字符、相对且安全（不能以反斜杠开头，每一段不能为空、不能是 `.` / `..`，不含 `<>:"/|?*` 和控制字符，不能是 CON/PRN/AUX/NUL/CONIN$/CONOUT$/COM0-9/LPT0-9，不以点或空格结尾）；文件夹 `attrs & 0x10`、size = 0、排在它里面的东西之前；不区分大小写不能重名；total_bytes = 所有文件 size 之和。
- FileReq = 29（收方 → 源）：`FileReqMsg { uint32 list_id; uint32 file_idx; uint64 offset; uint32 length; uint32 req_id; uint32 rate_kbps; uint8 kind（0 Data / 1 Hash）; uint8 reserved[3]; }`（32 字节）。
  - Data：offset 是 `kFileChunkPayload = 1100` 的整数倍，length ≤ `kFileMaxReq = 66000`（60 块）。源按 rate_kbps 限速发出这一段的 FileData，**严格按收到请求的顺序处理**（收方据此判断丢包，D55）。
  - Hash：源从头读整个文件算 BLAKE2b-256，回 FileStatus HashOk。
  - req_id：收方单调递增，源在 FileData 里原样带回。
- FileData = 30（源 → 收方）：`FileDataHdr { uint32 list_id; uint32 file_idx; uint64 offset; uint32 req_id; }`（20 字节）+ min(1100, 文件大小 − offset) 字节内容。收方只收 offset 对齐、长度正确、自己要过的块，重复的丢弃。
- FileStatus = 31（双向）：`FileStatusMsg { uint32 list_id; uint32 file_idx（整份清单用 0xFFFFFFFF）; uint8 code; uint8 reserved[3]; uint64 value; uint8 hash[32]; }`（52 字节）。
  - 源 → 收方：HashOk = 0（value = 文件大小，hash = BLAKE2b-256）；ReadError = 1（读不了）；Changed = 2（大小 / 修改时间和清单里不一样了）；Gone = 3（清单已不在：源重启或超过 16 份被挤掉）。
  - 收方 → 源：Progress = 10（value = 这份清单已收字节，每 0.5 秒最多一次）；Done = 11（全部收好、校验通过，value = 总字节；reserved[0] = 放在哪：0 不知道 / 1 桌面 / 2 鼠标所在的文件夹）；Failed = 12（value = FileFail：1 网络 / 2 读不了 / 3 源文件被改 / 4 校验不对 / 5 写不了 / 6 清单失效）。Done / Failed 发出后 0.3、0.6、1.2 秒各补发一次，源 3 秒内的重复忽略。
- 时序：
  - 复制粘贴：源剪贴板出现文件 → 发清单（purpose 1）→ 收方把虚拟文件放进剪贴板 → 用户粘贴时才开始 FileReq → 每个文件读完 FileReq(Hash) → 全部文件读完并校验 → Done。同一份清单可以粘贴多次（每次都重新拉）。
  - 拖进窗口（只有控制端 → 被控端）：控制端发清单（purpose 2，带落点）→ 被控端决定目标文件夹，逐个文件拉取写到 `名字.blinkdesk-part`，校验通过改名 → Done（或 Failed，删掉半截文件）。
- 旧版本不认识 27～31，直接丢弃。

## 17. 输入序号（内部版本 42 起）
- HelloAckExt.host_flags 加 `kHostFlagInputSeq = 2`：被控端认输入序号。
- 控制端只在对方带这个能力时，给 KeyDown(1) / KeyUp(2) / MouseButton(5) / MouseWheel(6) / ReleaseAll(8) 的 InputMsg 带序号：`reserved[0..1]` = uint16 序号（小端，从 1 起递增，0 跳过），`reserved[2]` bit0 = 1。同一条消息原样发 3 遍：立即、约 10 ms 后、约 40 ms 后。
- 被控端：带序号的，序号比这个连接上一次执行的大（`(int16)(s - last) > 0`）才执行，否则丢弃；不带序号的（鼠标移动、旧控制端）照常执行。新连接重新开始。
- 旧被控端不带能力 → 控制端不带序号、只发一遍。
- 内部版本 43 加：FileStatus 的 `code = Canceled(4)`（源 → 收方，整份清单）：源那边点了取消（D59）。收方按失败处理（FileFail `Canceled = 7`），删掉半截文件。源取消后对这份清单的 FileReq 一律回 Gone，旧收方据此停下。

## 18. 错误码 Kicked（内部版本 44 起）
- `ErrorCode::Kicked = 10`：被控端那边的人点了侧边栏上的「断开」。
  - 当前连接：被控端用加密通道发 3 次 `Error(Kicked)`，然后断开这个控制端。
  - 之后 10 秒内，同一 IP 的 Hello 一律明文回 `Error(Kicked)`（控制端只在没连上时认明文 Error，和 AuthFailed 一样）。
- 控制端收到 Kicked：提示「对方断开了连接」，整组窗口关掉，不再重连。旧控制端不认这个码，只在标题栏显示「被控端拒绝（错误码 10）」，10 秒后会自动连回来。

## 19. 隐私屏 PrivacyCtrl / PrivacyState（内部版本 46 起）
- `PrivacyCtrl = 32`（控制端第 1 块屏 → 被控端主进程）：`PrivacyCtrlMsg { uint8 on; uint8 reserved[3]; }`。变了马上发，连接期间每 2 秒补发一次（开着、关着都发）。分屏子进程收到不理。
- `PrivacyState = 33`（被控端主进程 → 控制端）：`PrivacyStateMsg { PrivacyStatus state; uint8 reserved[3]; }`，每个 `PrivacyCtrl` 都回一个。`PrivacyStatus`：0 关、1 开、2 系统不支持（Windows 早于 2004）、3 失败（建窗口或设显示亲和失败）。
- 被控端断开当前控制端（Bye / 超时 / Kicked / 新连接顶掉）时自己关掉隐私屏，不等消息。
- 旧被控端（≤ 45）不认 `PrivacyCtrl`，什么都不回；控制端要求开后 3 秒没收到 `PrivacyState` 就当对方是旧版本，按钮变回「关」并提示。旧控制端不会发 `PrivacyCtrl`，被控端隐私屏一直关着。

## 20. AudioCtrl 加 host_mute（内部版本 47 起）
- `AudioCtrlMsg { uint8 on; uint8 host_mute; uint8 reserved[2]; }`：原来的第 1 个保留字节改作 `host_mute`，1 = 被控电脑自己别出声（把默认播放设备静音），控制端照样收声音。发送节奏不变（变了马上发、每 2 秒补发）。
- 旧控制端这个字节是 0（= 不静音），旧被控端不看这个字节。被控端在控制端断开 / 超时时自己改回原样。

## 21. 从被控端拖文件出来（内部版本 50 起）
- `DragOutReq = 34`（控制端 → 被控端）：`DragOutReqMsg { uint32 press; }`。控制端按住左键拖到远程窗口外面时发一次；press 是控制端这一下按键的编号。
- `DragOutReply = 35`（被控端 → 控制端）：`DragOutReplyMsg { uint32 press; uint32 list_id; DragOutResult result; uint8 reserved[3]; }`，result：0 不是文件、1 是文件（随后发 list_id 那份清单）、2 是文件但清单没发成。
- `FilePurpose::DragOut = 3`：从被控端拖出来的清单，收方交给本机拖放（没人接就当复制）。旧版本不认这个值，清单会被丢掉，所以被控端在 HelloAckExt 的 host_flags 里带 `kHostFlagDragOut = 4`，控制端只在对方带这个标志时发 DragOutReq。
