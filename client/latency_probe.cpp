#include "client/latency_probe.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <numeric>

#include "common/log.h"

namespace rc::client {

namespace {
constexpr uint64_t kProbeTimeoutUs = 1'000'000;
}

void LatencyProbe::Start(int count, uint64_t interval_us) {
  std::lock_guard lk(mu_);
  active_ = true;
  target_ = count;
  interval_us_ = interval_us;
  pending_id_ = 0;
  next_due_ = 0;
  timeouts_ = 0;
  samples_.clear();
  log::Info("延迟测量开始：{} 次，间隔 {} ms（被控端须带 --probe 启动）", count, interval_us / 1000);
}

bool LatencyProbe::active() {
  std::lock_guard lk(mu_);
  return active_;
}

uint32_t LatencyProbe::Poll(uint64_t now_us) {
  std::lock_guard lk(mu_);
  if (!active_) return 0;
  if (pending_id_ != 0) {
    if (now_us - pending_t0_ < kProbeTimeoutUs) return 0;
    Record(0, true);
    pending_id_ = 0;
    if (!active_) return 0;
  }
  if (now_us < next_due_) return 0;
  pending_id_ = ++last_id_;
  pending_t0_ = now_us;
  return pending_id_;
}

bool LatencyProbe::Pending(uint32_t* id) {
  std::lock_guard lk(mu_);
  if (!active_ || pending_id_ == 0) return false;
  *id = pending_id_;
  return true;
}

void LatencyProbe::Observe(uint32_t id, bool white, uint64_t now_us) {
  std::lock_guard lk(mu_);
  if (!active_ || id != pending_id_) return;
  bool expect_white = (id & 1) != 0;  // 被控端按 id 奇偶设置颜色
  if (white != expect_white) return;
  Record((now_us - pending_t0_) / 1000.0, false);
  pending_id_ = 0;
  next_due_ = now_us + interval_us_;
}

void LatencyProbe::Record(double ms, bool timeout) {
  if (timeout) {
    timeouts_++;
    log::Warn("探针 {} 超时（1 秒内没看到色块翻转）", pending_id_);
    // 被控端没开探针时，「等黑」的偶数号会碰巧命中、混进假样本；前 10 次里超时 3 次就整次作废
    // （实机：直接运行 rc-host.exe 没带 --probe，刷了几十条超时）
    if (timeouts_ >= 3 && static_cast<int>(samples_.size()) + timeouts_ <= 10) {
      active_ = false;
      samples_.clear();
      log::Warn("延迟测量取消：被控端好像没开延迟探针（直接运行了 rc-host.exe？请用 m1-host.cmd 启动，"
                "或给 rc-host.exe 加 --probe）。不影响正常使用");
      std::fprintf(stdout, "\n[延迟测量] 取消：被控端没开探针（请用 m1-host.cmd 启动被控端）\n");
      std::fflush(stdout);
      return;
    }
  } else {
    samples_.push_back(ms);
  }
  if (static_cast<int>(samples_.size()) + timeouts_ >= target_) Finish();
}

void LatencyProbe::Finish() {
  active_ = false;
  if (samples_.empty()) {
    log::Error("延迟测量失败：{} 次全部超时。检查被控端是否带 --probe、色块是否在被采集的屏幕上", timeouts_);
    std::fprintf(stdout, "\n[延迟测量] 失败：全部超时\n");
    return;
  }
  std::vector<double> s = samples_;
  std::sort(s.begin(), s.end());
  auto pct = [&](double p) { return s[std::min(s.size() - 1, static_cast<size_t>(p * (s.size() - 1) + 0.5))]; };
  double avg = std::accumulate(s.begin(), s.end(), 0.0) / s.size();
  auto line = std::format(
      "[延迟测量] 样本 {} 超时 {} | 最小 {:.1f} ms 平均 {:.1f} ms 中位 {:.1f} ms P95 {:.1f} ms 最大 {:.1f} ms | "
      "目标 < 50 ms：{}",
      s.size(), timeouts_, s.front(), avg, pct(0.5), pct(0.95), s.back(), pct(0.95) < 50.0 ? "达标" : "未达标");
  log::Info("{}", line);
  std::fprintf(stdout, "\n%s\n", line.c_str());
  std::fflush(stdout);

  // CSV：logs-<机器名>\latency-<机器名>-<时间>-<进程号>.csv（和其他日志放一起，不会重名）
  auto path = log::LogDir() / (L"latency-" + log::FileStem() + L".csv");
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
    std::fprintf(f, "index,latency_ms\n");
    for (size_t i = 0; i < samples_.size(); ++i) std::fprintf(f, "%zu,%.3f\n", i + 1, samples_[i]);
    std::fclose(f);
    log::Info("延迟明细已写入 {}", log::Narrow(path.wstring()));
  }
}

}  // namespace rc::client
