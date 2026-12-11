#pragma once
// 版本号。改版本时只改这里（和 app/blinkdesk.rc 里的 FILEVERSION / 版本字符串）。
//   kVersionText：给人看的版本号（界面左上角、文件属性、日志）。
//   kInternalBuild：内部版本号，每次发布加 1。两端握手时互相告知（HelloMsg.client_build / HelloAckExt.host_build），
//                   用来判断对方支持哪些功能（例如 ≥ 28 才支持加密连接），也用来判断要不要换掉正在运行的旧程序。
#include <cstdint>

namespace rc {
inline constexpr wchar_t kVersionText[] = L"1.0.0";
inline constexpr char kVersionTextA[] = "1.0.0";
inline constexpr uint32_t kInternalBuild = 53;
}  // namespace rc
