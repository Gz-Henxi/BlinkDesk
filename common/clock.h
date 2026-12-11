#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>

namespace rc {

// 单调时钟，微秒。只在同一台机器内比较。
// 保证跨线程也不倒退。虚拟机里不同 CPU 读到的计数器能差几微秒，A 线程刚记下的时间可能比 B 线程随后读到的还「晚」，
// 「现在 - 上次」用无符号减就变成一个天文数字（本机实测：拖放刚开始 0.1 秒就报「30 秒没收到数据」）
inline uint64_t NowUs() {
  static const int64_t freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  static std::atomic<uint64_t> last{0};
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  uint64_t now = static_cast<uint64_t>((c.QuadPart / freq) * 1000000 + (c.QuadPart % freq) * 1000000 / freq);
  uint64_t prev = last.load(std::memory_order_relaxed);
  while (now > prev && !last.compare_exchange_weak(prev, now, std::memory_order_relaxed)) {
  }
  return now > prev ? now : prev;
}

inline double NowMs() { return NowUs() / 1000.0; }

}  // namespace rc
