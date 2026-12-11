// 被控端控制时把自己的鼠标指针换成透明的。
// 不处理的话，控制时能看到两个鼠标：自己的在前面跑，被控端的在后面追，像拖影。
// 原因：控制端本机光标是跟手的；被控端的光标在某些情况下（软件光标：虚拟显示器、放大了的指针、指针轨迹等）会被画进
// DDA 采到的画面里，经过编码、传输再显示，比本机光标晚几十毫秒，于是成了「后面追的那个」。
// 做法：控制端在用鼠标（收到绝对坐标移动）时，把系统各种标准光标都换成透明的（SetSystemCursor），画面里就没有了；
// 5 秒没动鼠标、游戏模式（相对鼠标，要看游戏里的光标）、断开时换回原样。分屏时几个被控端进程共用一块共享内存协调。
#pragma once
#include <windows.h>

#include <cstdint>

namespace rc::host {

class CursorHider {
 public:
  void Init();              // 启动时调：上次异常退出留下的透明光标在这里恢复
  void OnRemoteMove();      // 键鼠线程：注入绝对坐标移动之前调
  void Tick(bool game, bool has_peer);  // 键鼠线程每 100 ms：该恢复就恢复
  void Shutdown();          // 退出前
  bool hidden_by_me() const { return mine_; }

 private:
  void HideLocked();
  void RestoreLocked(const char* why);
  struct Shared {
    volatile LONG owner_pid;       // 谁换的（0 = 没换）
    volatile LONG64 last_move_ms;  // 任一进程最近一次远程鼠标移动（GetTickCount64）
  };
  Shared* sh_ = nullptr;
  HANDLE map_ = nullptr, mutex_ = nullptr;
  bool mine_ = false;
  bool game_ = false;
  HCURSOR saved_[16] = {};
  bool disabled_ = false;
};

// 系统箭头光标现在是不是全透明的（上次没恢复）
bool ArrowCursorIsBlank();

}  // namespace rc::host
