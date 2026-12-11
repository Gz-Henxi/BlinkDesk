// SendInput 注入（FR-301，M1 版）。M2 起改走虚拟 HID 驱动，本类保留为无驱动模式。
#pragma once
#include <windows.h>

#include <set>

#include "protocol/rc_wire.h"

namespace rc::host {

class SendInputInjector {
 public:
  // 被采集屏幕在虚拟桌面上的矩形，用于把 0..65535 归一化坐标映射回去
  void SetTargetRect(const RECT& r) { target_ = r; }
  const RECT& target() const { return target_; }
  // 前台程序隐藏/锁住了光标（游戏）：此时不做「移动没生效」检测
  void SetCaptured(bool c) { captured_ = c; }
  // VMware 在前台抓住了鼠标（由「移动没生效且目标在 VMware 窗口内」推断）；前台换掉后由调用方清除
  bool vm_grab_hint() const { return vm_grab_hint_; }
  void ClearVmGrabHint() { vm_grab_hint_ = false; }
  void Inject(const wire::InputMsg& m);
  void ReleaseAll();
  // 本进程注入后还没松开的鼠标按钮 / 键数
  size_t held_buttons() const { return buttons_down_.size(); }
  size_t held_keys() const { return keys_down_.size(); }
  // 从被控端拖文件出来：左键按着没松、按下时光标在哪、这是第几次按下
  bool left_dragging() const { return dragging_; }
  POINT drag_start() const { return drag_start_; }
  uint32_t drag_gen() const { return drag_gen_; }
  // 诊断：上次取走以来收到的各类输入条数与注入失败数（只在接收线程用）
  struct Counts {
    uint32_t keys = 0, moves = 0, rel_moves = 0, buttons = 0, wheels = 0, failed = 0;
  };
  Counts TakeCounts() {
    Counts c = counts_;
    counts_ = {};
    return c;
  }

 private:
  bool Send(INPUT* in, UINT n);
  void LogClickTarget();
  void OnMoveBlocked();
  Counts counts_;
  int click_logs_ = 0;
  // 注入的绝对移动没生效的检测（见 Inject 里的说明）
  POINT last_target_{};
  bool have_last_target_ = false;
  int move_misses_ = 0;
  bool captured_ = false;
  bool vm_grab_hint_ = false;
  std::set<wire::MouseBtn> blocked_buttons_;  // 按下时落在 VMware 内部被拦下的按钮（松开也拦）
  int vm_block_logs_ = 0;
  // 拖动诊断
  bool dragging_ = false;
  uint32_t drag_gen_ = 0;
  POINT drag_start_{}, drag_min_pt_{};
  LONG drag_min_edge_ = LONG_MAX;
  int drag_logs_ = 0;
  ULONGLONG last_unblock_ms_ = 0;
  int unblock_count_ = 0;
  int vm_release_count_ = 0;  // 自动按 Ctrl+Alt 让 VMware 放开鼠标的次数
  RECT target_{0, 0, 1920, 1080};
  std::set<uint32_t> keys_down_;     // scancode | (extended << 16)
  std::set<wire::MouseBtn> buttons_down_;
};

}  // namespace rc::host
