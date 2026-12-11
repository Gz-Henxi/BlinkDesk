// 端到端延迟测量（M1 DoD「有延迟测量工具输出」）。原理见 docs/plan.md §3：
// 控制端发探针 → 被控端翻转左上角色块 → 控制端在渲染后的画面里看到翻转。全程只用控制端时钟。
#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace rc::client {

class LatencyProbe {
 public:
  void Start(int count, uint64_t interval_us);
  bool active();

  // 网络线程调用：到时间就返回要发的探针 id（0 = 现在不发）
  uint32_t Poll(uint64_t now_us);
  // 渲染线程调用：当前是否在等某个探针的翻转
  bool Pending(uint32_t* id);
  // 渲染线程调用：读到的色块颜色
  void Observe(uint32_t id, bool white, uint64_t now_us);

  // 探针色块中心在画面里的像素坐标（与被控端 kProbeSize=48 对应）
  static constexpr int kSampleX = 24;
  static constexpr int kSampleY = 24;

 private:
  void Record(double ms, bool timeout);
  void Finish();

  std::mutex mu_;
  bool active_ = false;
  int target_ = 0;
  uint64_t interval_us_ = 0;
  uint32_t last_id_ = 0;
  uint32_t pending_id_ = 0;
  uint64_t pending_t0_ = 0;
  uint64_t next_due_ = 0;
  int timeouts_ = 0;
  std::vector<double> samples_;
};

}  // namespace rc::client
