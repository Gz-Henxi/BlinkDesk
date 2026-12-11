// 日志：按流分文件（main / conn / media），文件名带时间戳和 PID（FR-607 基础版）。
#pragma once
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

namespace rc::log {

enum class Stream { Main, Conn, Media };
enum class Level { Debug, Info, Warn, Error };

// app 用作文件名前缀，例如 "host" → logs-<机器名>\host-main-<机器名>-20261121-013000-1234.log
void Init(std::string_view app, bool also_console);
// 日志目录 logs-<机器名>\（不存在会创建）；文件名主体 <机器名>-<日期>-<时间>-<进程号>
std::filesystem::path LogDir();
std::wstring FileStem();
void Write(Stream s, Level lv, std::string_view msg);
void SetMinLevel(Level lv);

template <class... A>
void Info(std::format_string<A...> f, A&&... a) { Write(Stream::Main, Level::Info, std::format(f, std::forward<A>(a)...)); }
template <class... A>
void Warn(std::format_string<A...> f, A&&... a) { Write(Stream::Main, Level::Warn, std::format(f, std::forward<A>(a)...)); }
template <class... A>
void Error(std::format_string<A...> f, A&&... a) { Write(Stream::Main, Level::Error, std::format(f, std::forward<A>(a)...)); }
template <class... A>
void Debug(std::format_string<A...> f, A&&... a) { Write(Stream::Main, Level::Debug, std::format(f, std::forward<A>(a)...)); }
template <class... A>
void Conn(std::format_string<A...> f, A&&... a) { Write(Stream::Conn, Level::Info, std::format(f, std::forward<A>(a)...)); }
template <class... A>
void Media(std::format_string<A...> f, A&&... a) { Write(Stream::Media, Level::Info, std::format(f, std::forward<A>(a)...)); }

// HRESULT 转成 "0x887A0026" 形式
std::string Hr(long hr);
// UTF-16 → UTF-8
std::string Narrow(std::wstring_view w);

}  // namespace rc::log
