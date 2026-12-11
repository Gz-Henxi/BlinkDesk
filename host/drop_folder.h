// 拖进远程窗口的文件放到被控端哪里。
// 落点下面是资源管理器窗口 → 放进它正打开的文件夹；其他情况（桌面、别的程序、找不到）→ 放到当前用户的桌面。
#pragma once
#include <windows.h>

#include <string>
#include <vector>

namespace rc::host {

// pt：被控端虚拟桌面像素坐标。where 填给人看的说明（「桌面」/「鼠标所在的文件夹」）。调用线程要已初始化 COM（MTA 最好）。
// 1. 资源管理器正打开的文件夹：先问 Shell（IShellWindows）；系统服务 / 管理员方式下问不到用户的资源管理器，
// 改读它地址栏的文字（「地址: C:\…」）。
// 2. 鼠标正好落在一个文件夹图标上（资源管理器里或桌面上）→ 放进那个文件夹（UI 自动化取图标名字）。
// 被控端是系统服务 / 管理员方式时，上面这些都放到一个以「落点那个资源管理器的用户身份」临时起的
// 小帮手进程（rc-host.exe --drop-query）里做 —— 跟用户自己的资源管理器同一权限，Shell 一定问得到，
// Win11 的新地址栏也不用读。帮手起不来再在本进程里试。
std::wstring FolderAtPoint(POINT pt, std::wstring* where);
// 小帮手入口：算出落点，把结果写进被控端给的命名管道后退出
int DropQueryMain(const wchar_t* x, const wchar_t* y, const wchar_t* pipe);

// 从被控端拖文件出来。pt = 拖动起点（被控端虚拟桌面像素）。起点是资源管理器 / 桌面上一个选中的文件图标时，
// 返回选中的那些文件 / 文件夹的路径；不是（拖窗口、框选、别的程序）返回空。系统服务 / 管理员方式下也走小帮手（--drag-query）。
// 调用线程要已初始化 COM
std::vector<std::wstring> DraggedFilesAt(POINT pt);
// 小帮手入口：管道名给「-」就打到标准输出（测试用）
int DragQueryMain(const wchar_t* x, const wchar_t* y, const wchar_t* pipe);

// 从资源管理器地址栏的文字里取路径：「地址: C:\Users\a」→「C:\Users\a」，「Address: \\nas\share」→「\\nas\share」。
// 取不到（「地址: 此电脑」这种特殊位置）返回空
inline std::wstring PathFromAddressText(const std::wstring& s) {
  for (size_t i = 0; i < s.size(); ++i) {
    const wchar_t c = s[i];
    const bool drive = ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) && i + 1 < s.size() && s[i + 1] == L':' &&
                       (i + 2 == s.size() || s[i + 2] == L'\\');
    const bool unc = c == L'\\' && i + 2 < s.size() && s[i + 1] == L'\\' && s[i + 2] != L'\\';
    if (!drive && !unc) continue;
    if (drive && i > 0 && ((s[i - 1] >= L'A' && s[i - 1] <= L'Z') || (s[i - 1] >= L'a' && s[i - 1] <= L'z'))) continue;
    std::wstring p = s.substr(i);
    while (!p.empty() && (p.back() == L' ' || p.back() == L'\t')) p.pop_back();
    if (p.size() == 2) p += L'\\';  // 「C:」→「C:\」
    return p;
  }
  return {};
}
// 当前登录用户的桌面（系统服务方式下按会话用户取，不是 SYSTEM 自己的桌面）
std::wstring UserDesktop();
// 系统服务方式（SYSTEM）下：放宽本进程的 COM 访问权限，让用户的资源管理器能从我们放进剪贴板的「远程文件」里读数据
void InitComSecurityIfSystem();
bool RunningAsSystem();

}  // namespace rc::host
