<p align="center">
  <img src="docs/logo.png" width="96" alt="BlinkDesk">
</p>

<h1 align="center">BlinkDesk</h1>

<p align="center">
  低延迟的 Windows 远程桌面 · 点对点直连，不经过任何服务器
</p>

<p align="center">
  <a href="https://github.com/Gz-Henxi/BlinkDesk/releases/latest"><img src="https://img.shields.io/github/v/release/Gz-Henxi/BlinkDesk?label=%E4%B8%8B%E8%BD%BD" alt="下载"></a>
  <a href="https://github.com/Gz-Henxi/BlinkDesk/actions/workflows/build.yml"><img src="https://github.com/Gz-Henxi/BlinkDesk/actions/workflows/build.yml/badge.svg" alt="编译"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/Gz-Henxi/BlinkDesk" alt="许可"></a>
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011-0078D6" alt="Windows 10 | 11">
</p>

<p align="center">
  <a href="README.en.md">English</a> · <b>中文</b>
</p>

<p align="center">
  <a href="#下载">下载</a> ·
  <a href="docs/使用说明.md">使用说明</a> ·
  <a href="#从源码编译">编译</a> ·
  <a href="#安全">安全</a> ·
  <a href="CONTRIBUTING.md">参与贡献</a>
</p>

两台电脑在同一个局域网、或同一个组网工具（Tailscale、ZeroTier、EasyTier、Radmin VPN、蒲公英……）里就能直接连。没有账号、没有中转服务器，画面和键鼠只在两台电脑之间走。

![主窗口](docs/screenshot-main.png)

## 功能

- **低延迟画面**：DXGI 桌面复制采集 → NVENC 硬件编码 → UDP → Media Foundation 硬件解码 → D3D11 渲染。码率按线路自动调整。
- **多屏**：对方每块屏一个标签，可以拖成单独的窗口；能给对方新加一块虚拟屏（Parsec VDD 驱动，自动下载安装）。
- **游戏模式**：对方电脑上的程序锁住或全屏隐藏光标时（一般是游戏），自动改用相对鼠标，光标锁在画面里；也可以按 Ctrl+Alt+G 手动切换。
- **声音**：对方电脑的声音无损传过来；可以让对方电脑静音、你这边照样听。
- **剪贴板和文件**：文字、图片、文件双向复制粘贴；把文件拖进远程窗口，或从远程窗口直接拖到本机文件夹，落点就是松手的位置。
- **隐私屏**：控制时让对方的屏幕变黑。
- **无人值守**：以系统服务方式运行，开机就能连，能操作登录界面和管理员弹窗。
- **加密**：CPace 密码握手（密码不在网上传）+ 逐包 XChaCha20-Poly1305 加密；输错密码有锁定。

![标签栏](docs/screenshot-tabs.png)

## 下载

到 [Releases](https://github.com/Gz-Henxi/BlinkDesk/releases/latest) 下载 `BlinkDesk-<版本>-win64-….zip`，解压到本机硬盘，双击 `RemoteControl.exe`。

- 两台电脑都要装：被控的那台点「让别人控制我」→「开始被控」；另一台点「控制别的电脑」，填被控那台显示的 9 位设备码和密码就能连。详细步骤和常见问题见 **[使用说明](docs/使用说明.md)**。
- 系统要求：Windows 10 / 11（64 位）。
- **被控端没有 NVIDIA 显卡时**（AMD、Intel 核显）：要自己放一个 OpenH264 的 DLL（Cisco 的许可不允许随程序打包，见[已知问题](#已知问题)）。按 [OpenH264 发布页](https://github.com/cisco/openh264/releases) 里给的 Cisco 下载地址下载 `openh264-2.4.1-win64.dll.bz2`，用 7-Zip 解压，把 `openh264-2.4.1-win64.dll` 放到 `RemoteControl.exe` 旁边。控制端不需要。
- 程序没有数字签名，Windows 可能弹「Windows 已保护你的电脑」：点「更多信息」→「仍要运行」。

## 从源码编译

需要 Visual Studio 2022 或 Build Tools 2022（勾选「使用 C++ 的桌面开发」，里面带 Windows SDK、CMake、Ninja）。

```powershell
git clone https://github.com/Gz-Henxi/BlinkDesk.git
cd BlinkDesk
scripts\build.cmd                                                # 输出到 build\release\bin
build\release\bin\rc-tests.exe                                   # 单元测试
powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -NoOpenH264   # 打 zip 到 dist\
```

OpenH264 的 DLL 不在仓库里，没有它也能编译。要测试没有 NVIDIA 显卡的被控端，就按上面「下载」里的方法拿到 DLL，放到 `third_party\openh264\bin\`（SHA-256 `081b0c081480d177cbfddfbc90b1613640e702f875897b30d8de195cde73dd34`），编译时会自动拷到输出目录。

### 代码结构

| 目录 | 内容 |
|---|---|
| `app/` | `RemoteControl.exe`：图形界面，启动被控端 / 控制端、设备码查找、连接记录、系统服务安装 |
| `host/` | `rc-host.exe`：被控端（采集、编码、键鼠注入、声音、虚拟屏、防火墙检查、系统服务） |
| `client/` | `rc-client.exe`：控制端（解码、渲染、标签栏、键鼠转发、声音播放） |
| `common/` | 两端共用：可靠传输、加密通道、设备码与密码、剪贴板和文件传输、日志、版本号 |
| `protocol/` | 线上格式 `rc_wire.h`，说明见 [docs/protocol.md](docs/protocol.md) |
| `tests/` | 单元测试（无第三方框架） |
| `third_party/` | Monocypher、NVENC 头文件、OpenH264 头文件，见 [third_party/README.md](third_party/README.md) |

## 安全

- 能不能连只看连接密码，不按对方的网络地址拦（和 RustDesk 的做法一样）。同一个地址 1 分钟内输错 5 次锁 1 分钟，所有地址合计输错 30 次全部暂停 1 分钟。
- 被控电脑如果直接有公网 IP 或做了端口映射（UDP 47800 起），外网的人可以来试密码。不想这样：在 `%ProgramData%\RemoteControl\host.ini` 里加 `[security]` 下的 `only_local=1`，只接受局域网和本机网卡网段里的地址。
- 按设备码查找电脑（局域网里的查找）不加密，同一个网络里的设备能看到设备码和电脑名；密码握手之后的所有内容都加密。
- 发现安全问题请看 [SECURITY.md](SECURITY.md)，不要公开提 Issue。

## 已知问题

- **没有中转服务器**：两台电脑必须能直接互相连通（同一个局域网，或同一个组网工具）。
- **OpenH264**：Cisco 替用户付 H.264 专利费的条件之一是 DLL 由用户的电脑单独从 Cisco 下载，所以发布包不带它，没有 NVIDIA 显卡的被控端要自己放（见「下载」）。以后会改成程序自动从 Cisco 下载。
- 只支持 Windows；界面只有中文。

## 参与贡献

欢迎提 Issue 和 Pull Request，先看 [CONTRIBUTING.md](CONTRIBUTING.md)。版本变化见 [CHANGELOG.md](CHANGELOG.md)。

## 许可

[MIT License](LICENSE)。第三方组件的许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
