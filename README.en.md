# BlinkDesk

A low-latency remote desktop for Windows. Two PCs on the same LAN, or on the same overlay network (Tailscale, ZeroTier, EasyTier, Radmin VPN, …), connect to each other directly. No account and no relay server: video and input only travel between the two machines.

> The user interface and the [user guide](docs/使用说明.md) are in Chinese only for now.

![Main window](docs/screenshot-main.png)

## Features

- **Low latency**: DXGI Desktop Duplication → NVENC hardware encoding → UDP → Media Foundation hardware decoding → D3D11 rendering, with adaptive bitrate.
- **Multiple monitors**: one tab per remote monitor; tabs can be dragged out into separate windows; add a virtual monitor on the remote PC (Parsec VDD driver, downloaded and installed automatically).
- **Game mode**: detects full-screen games, switches to relative mouse input and confines the cursor.
- **Audio**: lossless remote audio; optionally mute the remote PC while you keep listening.
- **Clipboard and files**: text, images and files in both directions; drag files into the remote window, or drag them out of it straight into a local folder.
- **Privacy screen**: blanks the remote monitor while you work.
- **Unattended access**: runs as a Windows service, reachable from boot, can operate the sign-in screen and UAC prompts.
- **Encryption**: CPace password-authenticated key exchange (the password never goes over the wire) plus per-packet XChaCha20-Poly1305; failed attempts are rate-limited.

## Download

Get the zip from [Releases](https://github.com/Gz-Henxi/BlinkDesk/releases/latest), extract it to a local disk and run `RemoteControl.exe` on both PCs.

Requirements: Windows 10 / 11, 64-bit. A host **without an NVIDIA GPU** needs Cisco's OpenH264 DLL, which may not be bundled (see below): download `openh264-2.4.1-win64.dll.bz2` via the Cisco link on the [OpenH264 releases page](https://github.com/cisco/openh264/releases), extract it and put `openh264-2.4.1-win64.dll` next to `RemoteControl.exe`.

## Building

Visual Studio 2022 or Build Tools 2022 with the "Desktop development with C++" workload (Windows SDK, CMake, Ninja).

```powershell
scripts\build.cmd                  # output: build\release\bin
build\release\bin\rc-tests.exe     # unit tests
powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -NoOpenH264   # zip in dist\
```

## Security

Access is controlled by the connection password only, not by the peer's IP range (as in RustDesk). 5 wrong passwords per minute from one address lock that address for a minute; 30 per minute in total pause all attempts for a minute. To accept LAN / local-subnet peers only, set `only_local=1` under `[security]` in `%ProgramData%\RemoteControl\host.ini`. Please report vulnerabilities privately, see [SECURITY.md](SECURITY.md).

## Known limitations

- No relay server: the two PCs must be able to reach each other directly.
- OpenH264: Cisco covers the H.264 patent royalties only if the binary is downloaded separately from Cisco, so releases do not include it.
- Windows only; Chinese UI only.

## License

[MIT](LICENSE). Third-party components: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
