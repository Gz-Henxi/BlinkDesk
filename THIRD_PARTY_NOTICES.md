# 第三方组件

| 组件 | 用在哪 | 许可 | 在仓库里的位置 |
|---|---|---|---|
| [Monocypher](https://monocypher.org/) | CPace 密码握手、逐包加密（XChaCha20-Poly1305、BLAKE2b、X25519） | BSD-2-Clause 或 CC0-1.0 二选一 | `third_party/monocypher/`（许可全文见 `LICENCE.md`） |
| NVIDIA Video Codec SDK 头文件 `nvEncodeAPI.h`（取自 [FFmpeg/nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers)） | NVENC 硬件编码；运行时加载显卡驱动自带的 `nvEncodeAPI64.dll` | MIT（许可写在头文件开头） | `third_party/nvenc/include/` |
| [OpenH264](https://github.com/cisco/openh264) 头文件 | 没有 NVIDIA 显卡时的 H.264 编码、软件解码 | BSD-2-Clause（许可写在头文件开头） | `third_party/openh264/include/` |
| OpenH264 二进制 `openh264-2.4.1-win64.dll` | 同上，运行时加载 | Cisco 二进制许可（见下） | **不在仓库里** |
| Parsec Virtual Display Driver 0.41 | 「新加虚拟屏」 | Parsec 的许可 | **不在仓库里**；被控端第一次用时从 `builds.parsec.app` 下载，安装前核对数字签名 |

## OpenH264

OpenH264 Video Codec provided by Cisco Systems, Inc.

Cisco 为它自己发布的 OpenH264 二进制支付 MPEG LA 的 H.264 专利费，条件见 <http://www.openh264.org/BINARY_LICENSE.txt>，其中包括：二进制要由用户的设备单独从 Cisco 下载，不能事先和第三方软件打包在一起。所以本仓库和公开发布的包不带这个 DLL。
