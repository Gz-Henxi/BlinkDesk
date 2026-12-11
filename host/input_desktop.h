// 跟随「输入桌面」：登录界面、锁屏后的密码框、UAC 弹窗都在 Winlogon 安全桌面上，
// 普通的 Default 桌面上采集不到、注入不进去。以系统服务（SYSTEM）运行时，采集线程和收包（注入）线程定期调用，
// 输入桌面变了就把本线程切过去。普通 / 管理员权限打不开 Winlogon 桌面，调用无效果。
#pragma once
#include <string>

namespace rc::host {

// 本线程已经在输入桌面上返回 false；切换成功返回 true（调用方要重建采集器）。name_out = 现在的桌面名
bool FollowInputDesktop(std::wstring* name_out = nullptr);

}  // namespace rc::host
