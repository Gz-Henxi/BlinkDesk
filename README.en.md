<p align="center">
  <img src="docs/logo.png" width="96" alt="BlinkDesk">
</p>

<h1 align="center">BlinkDesk</h1>

<p align="center">
  Low-latency remote desktop for Windows · peer-to-peer, no server in between
</p>

<p align="center">
  <a href="https://github.com/Gz-Henxi/BlinkDesk/releases/latest"><img src="https://img.shields.io/github/v/release/Gz-Henxi/BlinkDesk?label=download" alt="Download"></a>
  <a href="https://github.com/Gz-Henxi/BlinkDesk/actions/workflows/build.yml"><img src="https://github.com/Gz-Henxi/BlinkDesk/actions/workflows/build.yml/badge.svg" alt="Build"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/Gz-Henxi/BlinkDesk" alt="License"></a>
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011-0078D6" alt="Windows 10 | 11">
</p>

<p align="center">
  <b>English</b> · <a href="README.md">中文</a>
</p>

<p align="center">
  <a href="#download">Download</a> ·
  <a href="#building-from-source">Build</a> ·
  <a href="#security">Security</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

Two PCs on the same LAN, or in the same overlay network (Tailscale, ZeroTier, EasyTier, Radmin VPN, …), connect to each other directly. There is no account and no relay server: the picture, keyboard and mouse only travel between the two machines.

> **Note:** the user interface and the [user guide](docs/使用说明.md) are in Chinese for now. The steps below are enough to get connected.

![Main window](docs/screenshot-main.png)

## Features

- **Low latency**: DXGI Desktop Duplication capture → NVENC hardware encoding → UDP → Media Foundation hardware decoding → D3D11 rendering. The bitrate adapts to the link.
- **Multiple monitors**: one tab per remote monitor; a tab can be dragged out into its own window. You can add a virtual monitor to the remote PC (Parsec VDD driver, downloaded and installed automatically).
- **Game mode**: when a program on the remote PC locks or hides the cursor full-screen (typically a game), the client switches to relative mouse input and keeps the cursor inside the picture. Toggle by hand with Ctrl+Alt+G.
- **Audio**: the remote PC's sound is streamed losslessly. You can mute the remote speakers and still hear it on your side.
- **Clipboard and files**: text, images and files in both directions. Drag files into the remote window, or drag them out of it straight into a local folder; they land where you drop them.
- **Privacy screen**: blanks the remote monitor while you are in control.
- **Unattended access**: runs as a Windows service, so the PC is reachable right after boot, including the sign-in screen and UAC prompts.
- **Encryption**: CPace password handshake (the password never goes over the network) plus per-packet XChaCha20-Poly1305. Wrong passwords trigger a lockout.

![Tab bar](docs/screenshot-tabs.png)

## Download

Download `BlinkDesk-<version>-win64-….zip` from [Releases](https://github.com/Gz-Henxi/BlinkDesk/releases/latest), extract it to a local disk, and run `RemoteControl.exe`.

- Install it on both PCs. On the PC to be controlled, click **让别人控制我** (Let others control me) and then **开始被控** (Start). On the other PC, click **控制别的电脑** (Control another PC) and enter the 9-digit device code and the password shown on the first PC.
- Requirements: Windows 10 / 11, 64-bit.
- **If the controlled PC has no NVIDIA GPU** (AMD or Intel graphics), you need to add the OpenH264 DLL yourself — Cisco's license does not allow bundling it (see [Known limitations](#known-limitations)). Download `openh264-2.4.1-win64.dll.bz2` from the Cisco link on the [OpenH264 releases page](https://github.com/cisco/openh264/releases), extract it with 7-Zip, and put `openh264-2.4.1-win64.dll` next to `RemoteControl.exe`. The controlling PC does not need it.
- Windows SmartScreen may warn about the program because it is not code-signed. Click **More info → Run anyway**.

## Building from source

Requires Visual Studio 2022 or Build Tools 2022 with the "Desktop development with C++" workload (includes the Windows SDK, CMake and Ninja).

```powershell
git clone https://github.com/Gz-Henxi/BlinkDesk.git
cd BlinkDesk
scripts\build.cmd                                                # output: build\release\bin
build\release\bin\rc-tests.exe                                   # unit tests
powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -NoOpenH264   # zip into dist\
```

The OpenH264 DLL is not in the repository, and the project builds without it. To test a controlled PC without an NVIDIA GPU, get the DLL as described in [Download](#download) and put it in `third_party\openh264\bin\` (SHA-256 `081b0c081480d177cbfddfbc90b1613640e702f875897b30d8de195cde73dd34`); the build copies it to the output folder.

### Code layout

| Folder | Contents |
|---|---|
| `app/` | `RemoteControl.exe`: the GUI. Starts the host / client, device-code lookup, connection history, Windows service setup |
| `host/` | `rc-host.exe`: the controlled side (capture, encoding, input injection, audio, virtual monitor, firewall check, service) |
| `client/` | `rc-client.exe`: the controlling side (decoding, rendering, tab bar, input forwarding, audio playback) |
| `common/` | Shared by both sides: reliable transport, encrypted channel, device code and password, clipboard and file transfer, logging, version |
| `protocol/` | Wire format `rc_wire.h`, documented in [docs/protocol.md](docs/protocol.md) (Chinese) |
| `tests/` | Unit tests (no third-party framework) |
| `third_party/` | Monocypher, NVENC headers, OpenH264 headers, see [third_party/README.md](third_party/README.md) |

Source comments and log messages are in Chinese.

## Security

- Whether a peer may connect depends only on the connection password, not on its network address (the same approach as RustDesk). Five wrong passwords from one address within a minute lock that address for a minute; 30 wrong passwords in total within a minute pause all attempts for a minute.
- If the controlled PC has a public IP or a port forward (UDP 47800 and up), anyone on the Internet can try passwords. To prevent this, add `only_local=1` under `[security]` in `%ProgramData%\RemoteControl\host.ini`; then only addresses on the LAN and on the PC's own network adapters' subnets are accepted.
- Device discovery (finding a PC by its device code) is not encrypted: it reveals the device code and computer name to devices on the same network. Everything after the password handshake is encrypted.
- Please report vulnerabilities privately as described in [SECURITY.md](SECURITY.md), not in a public issue.

## Known limitations

- **No relay server**: the two PCs must be able to reach each other directly (same LAN, or same overlay network).
- **OpenH264**: Cisco pays the H.264 patent royalties for users only if the DLL is downloaded separately from Cisco onto the user's PC, so the release does not include it. A controlled PC without an NVIDIA GPU needs it added by hand (see [Download](#download)). A future version will download it from Cisco automatically.
- Windows only; the interface is Chinese only.

## Contributing

Issues and pull requests are welcome; please read [CONTRIBUTING.md](CONTRIBUTING.md) first (Chinese, but English issues and PRs are fine). Changes between versions are listed in [CHANGELOG.md](CHANGELOG.md).

## License

[MIT License](LICENSE). Licenses of third-party components: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
