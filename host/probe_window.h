// 延迟探针窗口：被控端屏幕左上角的 48x48 色块。收到探针输入就在黑白之间翻转，
// 控制端在解码画面里检测翻转时刻，得到「输入→画面」的全链路延迟（plan.md §3）。
#pragma once
#include <windows.h>

namespace rc::host {

constexpr int kProbeSize = 48;
constexpr UINT kMsgProbeToggle = WM_APP + 1;

// 在 desktop_rect 左上角创建置顶窗口，必须在有消息循环的线程调用
HWND CreateProbeWindow(const RECT& desktop_rect);

}  // namespace rc::host
