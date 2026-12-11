// 系统服务模式：被控端以 Windows 服务（LocalSystem）运行，在用户桌面上以 SYSTEM 身份启动 rc-host。
// 原因：VMware 的虚拟机画面属于 vmware-vmx.exe（完整性 0x4000，系统级），管理员（0x3000）的模拟输入也会被 UIPI 丢掉；
// 市面上的远程软件都是这样做的。顺带以后锁屏、UAC 弹窗也能操作（M3）。
#pragma once
#include <string>

namespace rc::host {

constexpr wchar_t kServiceName[] = L"RemoteControlHost";

// 作为服务运行（由服务管理器以「rc-host.exe --service <参数>」启动）。child_args 原样传给会话里的 rc-host
int RunAsService(const std::wstring& child_args);

// 本进程是不是以 LocalSystem 身份运行
bool IsLocalSystem();

}  // namespace rc::host
