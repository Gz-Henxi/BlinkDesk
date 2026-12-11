#include "host/input_desktop.h"

#include <windows.h>

namespace rc::host {

namespace {
std::wstring DeskName(HDESK d) {
  wchar_t buf[128] = {};
  DWORD n = 0;
  if (!d || !GetUserObjectInformationW(d, UOI_NAME, buf, sizeof(buf), &n)) return L"";
  return buf;
}
}  // namespace

bool FollowInputDesktop(std::wstring* name_out) {
  HDESK in = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (!in) return false;  // 没权限（非 SYSTEM 时打不开 Winlogon）
  const std::wstring want = DeskName(in);
  const std::wstring cur = DeskName(GetThreadDesktop(GetCurrentThreadId()));
  if (name_out) *name_out = want;
  if (want.empty() || _wcsicmp(want.c_str(), cur.c_str()) == 0) {
    CloseDesktop(in);
    return false;
  }
  // 线程上不能有窗口或钩子，否则 SetThreadDesktop 失败（采集、收包线程都没有）
  if (!SetThreadDesktop(in)) {
    CloseDesktop(in);
    return false;
  }
  thread_local HDESK prev = nullptr;  // 上一个我们自己打开的桌面句柄，切走后关掉
  if (prev) CloseDesktop(prev);
  prev = in;
  return true;
}

}  // namespace rc::host
