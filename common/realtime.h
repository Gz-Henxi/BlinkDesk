// 降延迟用的调度优先级。
// 被控端跑游戏时 CPU/GPU 都被游戏占满，采集、编码、收发线程排不上队，画面和操作就会晚几毫秒到几十毫秒。
// 商用串流软件都会把这几条线程提到「多媒体/游戏」级别，并抬高 GPU 调度优先级。
#pragma once
#include <windows.h>

namespace rc {

// 整个进程提到「高于正常」。不用 HIGH/REALTIME：会和被控端上的游戏本身抢 CPU，反而掉帧
inline void BoostProcess() { SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS); }

// 当前线程：最高线程优先级 + 加入 MMCSS「Games」任务（系统多媒体调度，保证按时被调度）。
// avrt.dll 动态加载，缺了也不影响运行
inline void BoostThread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  using AvSetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
  static AvSetFn av_set = [] {
    HMODULE m = LoadLibraryW(L"avrt.dll");
    return m ? reinterpret_cast<AvSetFn>(GetProcAddress(m, "AvSetMmThreadCharacteristicsW")) : nullptr;
  }();
  if (av_set) {
    DWORD idx = 0;
    av_set(L"Games", &idx);
  }
}

// 被控端：抬高本进程的 GPU 调度优先级（采集、编码用的就是这个进程的 D3D 设备）。
// 游戏把显卡跑满时，桌面复制和 NVENC 的 GPU 任务要排在游戏后面，画面因此晚到；Sunshine 等串流软件同样这样做。
// 系统服务（SYSTEM）身份下才能设到 HIGH；普通权限失败就算了。返回是否成功
inline bool BoostGpuScheduling() {
  using SetPrioFn = LONG(APIENTRY*)(HANDLE, int);
  static SetPrioFn fn = [] {
    HMODULE m = GetModuleHandleW(L"gdi32.dll");
    if (!m) m = LoadLibraryW(L"gdi32.dll");
    return m ? reinterpret_cast<SetPrioFn>(GetProcAddress(m, "D3DKMTSetProcessSchedulingPriorityClass")) : nullptr;
  }();
  constexpr int kHigh = 4;  // D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH
  return fn && fn(GetCurrentProcess(), kHigh) == 0;
}

}  // namespace rc
