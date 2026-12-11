// 被控端侧边栏：被控制时贴在被控端主屏右边，显示「正在被远程控制」、对方地址、
// 连了多久、在收什么文件，以及「断开」按钮。可以收起成一个小把手，点一下再展开。
// 放在主屏右边偏上（离顶 15%），和控制端画面右边偏下的传输侧边栏错开；连上、开始收文件时都展开，只有用户点「收起」才收。
// 只有被控端主进程开（分屏子进程不开）。窗口在自己的线程里，不抢焦点。
#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace rc::host {

struct PanelState {
  bool connected = false;
  std::wstring peer;          // 对方地址（IP）
  uint64_t since_us = 0;      // 连上的时刻（NowUs）
  std::wstring files;         // 文件传输一行（空 = 没有）
  float files_frac = -1.0f;   // 文件进度 0～1，<0 不画
  uint32_t files_id = 0;      // 哪份文件清单（换了新的 = 又开始传文件，侧边栏自动展开）
};

// 开窗口线程。on_disconnect：用户点了「断开」（在窗口线程里调用，要快）
void PanelStart(std::function<void()> on_disconnect);
// 任意线程：更新显示（没变就不重画）
void PanelUpdate(const PanelState& s);
void PanelStop();

// 隐私屏。每块显示器盖一个黑窗口，用 SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)
// 不录进画面：被控电脑前的人看到黑屏，控制端照常看到桌面。黑窗口点击穿透，控制端的键鼠照常生效。
// 任意线程调用，实际在侧边栏线程里建 / 拆窗口；结果用 PanelPrivacyState 查（0 关 1 开 2 系统不支持 3 失败）
void PanelSetPrivacy(bool on);
int PanelPrivacyState();

}  // namespace rc::host
