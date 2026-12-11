// 虚拟屏：控制 Parsec 虚拟显示器驱动（Parsec VDD）。
// 驱动由被控端第一次用时从 Parsec 官网（builds.parsec.app）下载、核对签名后安装；这里只按公开的 IOCTL 接口增删虚拟屏。
// 接口参考 nomi-san/parsec-vdd（MIT）。驱动要求每 ≤100 ms 发一次心跳，约 1 秒收不到就拔掉所有虚拟屏，
// 所以本类自带心跳线程；进程退出（含崩溃）后虚拟屏会自动消失。
#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rc::host {

struct VirtualMode {
  int width = 0, height = 0, hz = 60;
};

// 解析 "2560x1440@60,1920x1080"（@hz 可省，默认 60）
std::vector<VirtualMode> ParseVirtualModes(const std::wstring& spec);

class ParsecVdd {
 public:
  ~ParsecVdd();
  // 打开驱动设备；没装驱动或权限不够返回 false（原因写日志）
  bool Open();
  int version() const { return version_; }
  // 加一块虚拟屏，返回驱动给的序号（失败 -1）
  int Add();
  // 拔掉一块（Add 返回的序号）
  void Remove(int idx);
  void RemoveAll();
  int last_added() const { return added_.empty() ? -1 : added_.back(); }

 private:
  bool Ioctl(DWORD code, const void* in, size_t in_len, DWORD* out, DWORD timeout_ms);
  void KeepAlive();

  HANDLE dev_ = INVALID_HANDLE_VALUE;
  int version_ = -1;
  std::mutex mu_;  // 驱动 IOCTL 串行化
  std::vector<int> added_;
  std::atomic<bool> stop_{false};
  std::thread ping_;
};

// 一键流程：按 modes 建虚拟屏 → 等系统识别 → 设分辨率并从左到右排在现有桌面右边。
// 返回这几块虚拟屏的 GDI 设备名（\\.\DISPLAYn，按 modes 顺序），失败返回空
std::vector<std::wstring> SetupVirtualDisplays(ParsecVdd* vdd, const std::vector<VirtualMode>& modes);

}  // namespace rc::host
