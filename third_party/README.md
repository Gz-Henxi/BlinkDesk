# 第三方依赖

| 目录 | 来源 | 版本 | 协议 | 说明 |
|---|---|---|---|---|
| `monocypher` | monocypher.org | 4.0.2 | BSD-2 / CC0 | 加密 |
| `openh264/include/wels` | github.com/cisco/openh264 `codec/api/wels` | v2.4.1 | BSD-2 | 只取 API 头文件 |
| `openh264/bin`（不进仓库） | Cisco 发布的二进制 | 2.4.1 | Cisco 二进制许可 | 运行时动态加载；SHA-256 `081b0c081480d177cbfddfbc90b1613640e702f875897b30d8de195cde73dd34`。获取方法见根目录 README |
| `nvenc/include` | github.com/FFmpeg/nv-codec-headers | n12.0.16.0（NVENC API 12.0） | MIT | 只用 `nvEncodeAPI.h`；运行时加载驱动自带的 `nvEncodeAPI64.dll`，需 NVIDIA 驱动 ≥ 522.25 |

许可汇总见根目录 `THIRD_PARTY_NOTICES.md`。
