#include "common/log.h"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <share.h>
#include <mutex>
#include <thread>

namespace rc::log {
namespace {

// 日志改成后台线程写。以前每行都在调用线程里 fwrite + fflush，程序从网络共享文件夹运行时
// 日志写在共享上，共享卡一下（实测 2～4.8 秒），收画面的网络线程和窗口线程就跟着停：画面冻住后一下子冲过来、
// 打字延迟。现在调用方只把行放进队列就返回，永远不等磁盘 / 网络
struct State {
  std::mutex q_mu;               // 只保护队列，拿锁时间极短
  std::condition_variable q_cv;
  std::deque<std::pair<int, std::string>> queue;  // (流, 一行)
  size_t dropped = 0;            // 队列满了丢掉的行数（写盘彻底卡住时防止内存涨）
  std::mutex file_mu;            // 保护文件写入（后台线程 / 退出时清空队列）
  FILE* files[3] = {};
  bool console = false;
  Level min = Level::Info;
  bool started = false;
} g;

constexpr size_t kMaxQueue = 20000;

const char* kStreamName[] = {"main", "conn", "media"};
const char* kLevelName[] = {"D", "I", "W", "E"};

std::wstring ExeDir() {
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::filesystem::path p(std::wstring(buf, n));
  return p.parent_path().wstring();
}

std::wstring ComputerName() {
  wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1];
  DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
  if (!GetComputerNameW(buf, &n)) return L"PC";
  return std::wstring(buf, n);
}

// 把一批行写进文件并 flush（拿着 file_mu）
void WriteBatch(std::deque<std::pair<int, std::string>>& batch, size_t dropped) {
  std::lock_guard lk(g.file_mu);
  bool touched[3] = {};
  if (dropped && g.files[0]) {
    const std::string w = std::format("（日志写入太慢，丢了 {} 行）\n", dropped);
    fwrite(w.data(), 1, w.size(), g.files[0]);
    touched[0] = true;
  }
  for (auto& [s, line] : batch) {
    if (FILE* f = g.files[s]) {
      fwrite(line.data(), 1, line.size(), f);
      touched[s] = true;
    }
  }
  for (int i = 0; i < 3; ++i)
    if (touched[i]) fflush(g.files[i]);
}

void WriterLoop() {
  for (;;) {
    std::deque<std::pair<int, std::string>> batch;
    size_t dropped = 0;
    {
      std::unique_lock lk(g.q_mu);
      g.q_cv.wait(lk, [] { return !g.queue.empty(); });
      batch.swap(g.queue);
      dropped = g.dropped;
      g.dropped = 0;
    }
    WriteBatch(batch, dropped);
    Sleep(50);  // 攒一攒再写，少 flush
  }
}

// 正常退出（exit / main 返回）时把队列里剩下的写完
void DrainAtExit() {
  std::deque<std::pair<int, std::string>> batch;
  size_t dropped = 0;
  {
    std::lock_guard lk(g.q_mu);
    batch.swap(g.queue);
    dropped = g.dropped;
  }
  WriteBatch(batch, dropped);
}

}  // namespace

// 日志目录：程序旁的 logs-<机器名>\。两台机器从同一个共享文件夹运行、或者把文件夹拷到同一处时都不会重名覆盖
std::filesystem::path LogDir() {
  static const std::filesystem::path dir = std::filesystem::path(ExeDir()) / (L"logs-" + ComputerName());
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

// 文件名前缀：<机器名>-<日期>-<时间>-<进程号>，同一台机器多次运行也不会重名
std::wstring FileStem() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  return std::format(L"{}-{:04}{:02}{:02}-{:02}{:02}{:02}-{}", ComputerName(), st.wYear, st.wMonth, st.wDay, st.wHour,
                     st.wMinute, st.wSecond, GetCurrentProcessId());
}

void Init(std::string_view app, bool also_console) {
  {
    std::lock_guard lk(g.file_mu);
    g.console = also_console;
    const auto dir = LogDir();
    const std::wstring stem = FileStem();
    const std::wstring wapp(app.begin(), app.end());
    for (int i = 0; i < 3; ++i) {
      // 例：host-main-DESKTOP-ABC-20261201-162844-16932.log；_SH_DENYNO 让程序运行时也能打开查看
      const std::wstring stream(kStreamName[i], kStreamName[i] + std::strlen(kStreamName[i]));
      auto path = dir / (wapp + L"-" + stream + L"-" + stem + L".log");
      g.files[i] = _wfsopen(path.wstring().c_str(), L"wb", _SH_DENYNO);
    }
  }
  std::lock_guard lk(g.q_mu);
  if (!g.started) {
    g.started = true;
    std::thread(WriterLoop).detach();
    std::atexit(DrainAtExit);
  }
}

void SetMinLevel(Level lv) { g.min = lv; }

void Write(Stream s, Level lv, std::string_view msg) {
  if (lv < g.min) return;
  SYSTEMTIME st;
  GetLocalTime(&st);
  auto line = std::format("{:02}:{:02}:{:02}.{:03} [{}] [{}] t{} {}\n", st.wHour, st.wMinute, st.wSecond,
                          st.wMilliseconds, kLevelName[static_cast<int>(lv)], kStreamName[static_cast<int>(s)],
                          GetCurrentThreadId(), msg);
  if (g.console) fwrite(line.data(), 1, line.size(), stderr);
  std::lock_guard lk(g.q_mu);
  if (g.queue.size() >= kMaxQueue) {
    ++g.dropped;
    return;
  }
  // 非 main 流的告警和错误同时写进 main，方便只看一个文件
  if (s != Stream::Main && lv >= Level::Warn) g.queue.emplace_back(0, line);
  g.queue.emplace_back(static_cast<int>(s), std::move(line));
  g.q_cv.notify_one();
}

std::string Hr(long hr) { return std::format("0x{:08X}", static_cast<unsigned long>(hr)); }

std::string Narrow(std::wstring_view w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string out(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
  return out;
}

}  // namespace rc::log
