// BlinkDesk 图形界面：启动被控端 / 控制端，用的人不用碰命令行。
// 一个窗口两页：「控制别的电脑」启动 rc-client，「让别人控制我」启动 rc-host。
// 只是外壳：串流、输入、虚拟屏都在 rc-host / rc-client 里，界面负责填参数、记住设置、托盘常驻。
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winnetwk.h>

#include <dwmapi.h>
#include <dxgi.h>
#include <uxtheme.h>

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <map>
#include <string>
#include <vector>

#include <objidl.h>
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>
#include <wincrypt.h>
#include <dpapi.h>

#include <memory>
#include <regex>
#include <thread>

#include "common/device_auth.h"
#include "common/hotkeys.h"
#include "common/net_scope.h"
#include "common/udp_socket.h"
#include "common/ui_dialog.h"
#include "common/version.h"

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

namespace auth = rc::auth;
constexpr UINT kMsgTray = WM_APP + 1;
constexpr UINT kMsgResolved = WM_APP + 2;  // 查找设备码结束（lParam = Found*）
constexpr UINT kMsgOnline = WM_APP + 3;    // 后台在线检测结束（lParam = ProbeResult*）
constexpr UINT kMsgAskUpdateService = WM_APP + 5;
constexpr UINT kMsgKeyRecorded = WM_APP + 4;  // 快捷键页录到一个组合键（wParam = 键码，lParam = 修饰键 | 0x100；0 = 取消）
constexpr UINT_PTR kTimerStatus = 1;
constexpr int kMaxHistory = 20;  // 连接记录最多留 20 台

enum Id : int {
  kTabClient = 100, kTabHost, kTabKeys,
  kRecent0 = 110,  // 110..113 最近连接卡片
  kHostCombo = 200, kConnect, kClientHint, kPassword, kRememberPw, kAllHistory,
  kIpList = 300, kStartHost, kHostStatus, kHostHint, kOpenLogs, kCopyAddr, kRefreshPw, kAutoStart,
  kKeyBtn0 = 600,  // 600..：快捷键页每一行右边的按钮（点了录新组合键）
  kKeysReset = 650,
  kTrayOpen = 400, kTrayStopExit,
  kHistList = 500, kHistConnect, kHistDelete,
  kPwEdit = 510, kPwRandom, kPwSave,
};

HINSTANCE g_inst;
HWND g_wnd;
HFONT g_font, g_font_big;
int g_dpi = 96;
enum Page { kPageClient, kPageHost, kPageKeys };
int g_page = kPageClient;
bool g_host_page = false;  // == (g_page == kPageHost)，旧代码沿用
std::vector<HWND> g_client_ctrls, g_host_ctrls, g_keys_ctrls;
HANDLE g_host_proc = nullptr;  // 正在运行的 rc-host
HANDLE g_job = nullptr;        // 本程序退出时连带结束 rc-host
NOTIFYICONDATAW g_tray{sizeof(NOTIFYICONDATAW)};
bool g_tray_added = false;

// BlinkDesk 图标（资源号 1，内部版本 37）：按要的像素尺寸取，ico 里有 16～256 共 10 个尺寸，各尺寸单独画过，不靠缩放
HICON AppIcon(int px) {
  static std::map<int, HICON> cache;
  if (auto it = cache.find(px); it != cache.end()) return it->second;
  HICON h = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, px, px, 0));
  if (!h) h = LoadIconW(nullptr, IDI_APPLICATION);
  return cache[px] = h;
}
bool g_elevated = false;      // 本程序是否以管理员身份运行（它启动的 rc-host 也会是管理员）
HANDLE g_single = nullptr;    // 单实例互斥量
ULONGLONG g_host_started_ms = 0;  // 被控端启动时间（判断「启动后马上退出」）
bool g_host_stopping = false;

bool IsElevatedProcess() {
  HANDLE tok = nullptr;
  TOKEN_ELEVATION e{};
  DWORD n = 0;
  const bool ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) &&
                  GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
  if (tok) CloseHandle(tok);
  return ok;
}

std::wstring g_origin;  // 从本机拷贝运行时：原来的程序文件夹（网络共享上的那份，日志回写到这里）
std::wstring PcName();

std::wstring SelfPath() {
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  return self;
}
std::wstring DirOf(const std::wstring& path) { return path.substr(0, path.find_last_of(L'\\')); }

// 程序文件夹在网络上（映射盘 X:\… 或 \\服务器\共享\…）
bool OnNetwork(const std::wstring& dir) {
  if (dir.rfind(L"\\\\", 0) == 0) return true;
  const std::wstring root = dir.size() >= 2 && dir[1] == L':' ? dir.substr(0, 2) + L"\\" : L"";
  return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
}

constexpr int kAppBuild = static_cast<int>(rc::kInternalBuild);  // 见 common/version.h
constexpr UINT kMsgQuitForUpgrade = WM_APP + 40;  // 新版本打开时请旧窗口退出

// 把程序文件夹（不含子文件夹）拷到本机 %LOCALAPPDATA%\RemoteControl\app-<内部版本>-<时间戳>\，返回本机那份 RemoteControl.exe；
// 失败返回空。以前固定拷到 app\，旧版本的远程窗口还开着时 rc-client.exe 被占着拷不进去，
// 结果界面是新的、远程窗口还是旧的。现在每个版本一个文件夹，永远不会被占；已经拷好的直接用（第二次打开更快）
std::wstring CopyToLocalApp(const std::wstring& dir) {
  wchar_t* local = nullptr;
  std::wstring root;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) root = local;
  CoTaskMemFree(local);
  if (root.empty()) return {};
  root += L"\\RemoteControl";
  CreateDirectoryW(root.c_str(), nullptr);
  WIN32_FILE_ATTRIBUTE_DATA src{};
  if (!GetFileAttributesExW((dir + L"\\RemoteControl.exe").c_str(), GetFileExInfoStandard, &src)) return {};
  const std::wstring name = std::format(L"app-{}-{:08x}", kAppBuild,
                                        src.ftLastWriteTime.dwLowDateTime ^ src.ftLastWriteTime.dwHighDateTime);
  const std::wstring target = root + L"\\" + name;
  const std::wstring done_mark = target + L"\\.copied";
  if (GetFileAttributesW(done_mark.c_str()) == INVALID_FILE_ATTRIBUTES) {
    CreateDirectoryW(target.c_str(), nullptr);
    bool ok = true;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return {};
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;  // logs 等子文件夹不拷
      if (!CopyFileW((dir + L"\\" + fd.cFileName).c_str(), (target + L"\\" + fd.cFileName).c_str(), FALSE)) ok = false;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    if (!ok) return {};  // 没拷全就别用（会新旧混着），照旧在共享上运行
    HANDLE m = CreateFileW(done_mark.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (m != INVALID_HANDLE_VALUE) CloseHandle(m);
  }
  // 顺手清掉别的旧版本文件夹（正在用的删不掉，跳过）
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileW((root + L"\\app*").c_str(), &fd);
  if (f != INVALID_HANDLE_VALUE) {
    do {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || name == fd.cFileName) continue;
      std::error_code ec;
      std::filesystem::remove_all(root + L"\\" + fd.cFileName, ec);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
  }
  const std::wstring exe = target + L"\\RemoteControl.exe";
  return GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES ? exe : L"";
}

// 已经开着一个旧版本（常见：开机自动启动后托盘里那个）时，双击新版本只会把旧窗口叫出来，
// 用的一直是旧版本。所以先让旧的退出，再开新的
void ReplaceOlderInstance() {
  HWND w = FindWindowW(L"RemoteControlApp", nullptr);
  if (!w) return;
  const int b = static_cast<int>(reinterpret_cast<INT_PTR>(GetPropW(w, L"rc.build")));
  if (b >= kAppBuild) return;
  DWORD pid = 0;
  GetWindowThreadProcessId(w, &pid);
  HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
  PostMessageW(w, kMsgQuitForUpgrade, 0, 0);  // 的会自己退出；更旧的不认识，等一下后强制结束
  if (!p) return;  // 旧的是管理员身份开的，结束不了：照旧把它叫出来
  if (WaitForSingleObject(p, 1500) == WAIT_TIMEOUT) {
    TerminateProcess(p, 0);
    WaitForSingleObject(p, 3000);
  }
  CloseHandle(p);
  Sleep(200);  // 等单实例锁放开
}

// 留一个普通权限、无窗口的「日志回写」小进程：proc 运行期间每 2 秒把 local_dir\logs-<机器名> 的新日志拷回 dst_logs
void StartLogMirror(HANDLE proc, const std::wstring& local_dir, const std::wstring& dst_logs) {
  HANDLE inh = nullptr;
  DuplicateHandle(GetCurrentProcess(), proc, GetCurrentProcess(), &inh, SYNCHRONIZE, TRUE, 0);
  if (!inh) return;
  const std::wstring self = SelfPath();
  std::wstring cmd = L"\"" + self + L"\" --log-mirror \"" + local_dir + L"\" " +
                     std::to_wstring(reinterpret_cast<uintptr_t>(inh)) + L" \"" + dst_logs + L"\"";
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, DirOf(self).c_str(), &si, &pi)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  CloseHandle(inh);
}

// 从网络共享文件夹双击打开时，先把程序拷到本机再从本机运行（普通权限），日志由回写小进程拷回共享。
// 内部版本 36 以前界面每次都以管理员打开，提权前本来就会拷到本机；36 去掉每次提权后，程序和日志直接在共享上跑，
// 共享一卡（实测 2～4.8 秒），控制端画面冻住、打字延迟。返回 true = 本机那份已启动，本进程该退出
bool RelaunchFromLocalCopy(const wchar_t* args) {
  if (!g_origin.empty()) return false;
  const std::wstring self = SelfPath(), dir = DirOf(self);
  if (!OnNetwork(dir)) return false;
  const std::wstring exe = CopyToLocalApp(dir);
  if (exe.empty()) return false;  // 拷不了就照旧在共享上运行
  std::wstring params = (args ? std::wstring(args) : L"") + L" --origin \"" + dir + L"\"";
  SHELLEXECUTEINFOW sei{sizeof(sei)};
  sei.fMask = SEE_MASK_NOCLOSEPROCESS;
  sei.lpVerb = L"open";
  sei.lpFile = exe.c_str();
  sei.lpParameters = params.c_str();
  sei.nShow = SW_SHOWNORMAL;
  if (!ShellExecuteExW(&sei)) return false;
  if (sei.hProcess) {
    StartLogMirror(sei.hProcess, DirOf(exe), dir + L"\\logs-" + PcName());
    CloseHandle(sei.hProcess);
  }
  return true;
}

// 以管理员身份重新打开自己（会弹 UAC）。成功返回 true，调用方随后退出；用户点了「否」返回 false
// 为什么要管理员：装 / 更新被控服务
bool RelaunchElevated(bool start_host = false, bool stop_host = false) {
  const std::wstring self = SelfPath();
  // 程序在网络盘上时：管理员身份启动的进程用不了普通用户登录网络盘的凭据，连盘符都看不到，
  // 结果「点了是，旧窗口关了，新窗口没出来」（内部版本 18、20 实测）。所以先拷到本机再提权
  std::wstring path = self;
  if (g_origin.empty() && OnNetwork(DirOf(self))) {
    path = CopyToLocalApp(DirOf(self));
    if (path.empty()) {
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"没法从共享文件夹启动", L"请把整个程序文件夹拷到本机硬盘后再打开。");
      return false;
    }
  }
  // 日志要回写到的原程序文件夹：已经是本机拷贝运行的，沿用它记着的原位置
  const std::wstring orig_dir = !g_origin.empty() ? g_origin : DirOf(self);
  const bool local_copy = path != self || !g_origin.empty();
  if (g_single) {  // 先放开单实例锁，否则新进程会以为已经开着一个
    CloseHandle(g_single);
    g_single = nullptr;
  }
  std::wstring params = start_host ? L"--elevated --start-host" : stop_host ? L"--elevated --stop-host" : L"--elevated";
  if (local_copy) params += L" --origin \"" + orig_dir + L"\"";
  SHELLEXECUTEINFOW sei{sizeof(sei)};
  sei.fMask = SEE_MASK_NOCLOSEPROCESS;
  sei.lpVerb = L"runas";
  sei.lpFile = path.c_str();
  sei.lpParameters = params.c_str();
  sei.nShow = SW_SHOWNORMAL;
  if (ShellExecuteExW(&sei)) {
    // 管理员进程写不了网络盘：日志由本（普通权限）进程留下的回写小进程拷回原文件夹
    if (local_copy && sei.hProcess) StartLogMirror(sei.hProcess, DirOf(path), orig_dir + L"\\logs-" + PcName());
    if (sei.hProcess) CloseHandle(sei.hProcess);
    return true;
  }
  g_single = CreateMutexW(nullptr, TRUE, L"RemoteControl.App.Single");
  return false;
}

int S(int v) { return MulDiv(v, g_dpi, 96); }

std::wstring ExeDir() {
  wchar_t buf[MAX_PATH];
  GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::wstring p(buf);
  return p.substr(0, p.find_last_of(L'\\'));
}


std::wstring PcName() {
  wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1];
  DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
  if (!GetComputerNameW(pc, &n)) return L"PC";
  return std::wstring(pc, n);
}

// 把 src 里本次运行产生的日志增量拷到 dst（只追加新增的部分；写日志的进程开着文件，不能用 CopyFile）
void MirrorLogs(const std::wstring& src, const std::wstring& dst, const FILETIME& since) {
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileW((src + L"\\*.log").c_str(), &fd);
  if (f == INVALID_HANDLE_VALUE) return;
  CreateDirectoryW(dst.c_str(), nullptr);
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    if (CompareFileTime(&fd.ftLastWriteTime, &since) < 0) continue;  // 以前的旧日志不拷
    const std::wstring from = src + L"\\" + fd.cFileName, to = dst + L"\\" + fd.cFileName;
    HANDLE in = CreateFileW(from.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
    if (in == INVALID_HANDLE_VALUE) continue;
    HANDLE out = CreateFileW(to.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (out != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER in_size{}, out_size{};
      GetFileSizeEx(in, &in_size);
      GetFileSizeEx(out, &out_size);
      if (out_size.QuadPart > in_size.QuadPart) {  // 不该发生；保险起见整份重拷
        out_size.QuadPart = 0;
        SetFilePointerEx(out, out_size, nullptr, FILE_BEGIN);
        SetEndOfFile(out);
      }
      if (in_size.QuadPart > out_size.QuadPart) {
        SetFilePointerEx(in, out_size, nullptr, FILE_BEGIN);
        SetFilePointerEx(out, out_size, nullptr, FILE_BEGIN);
        static char buf[64 * 1024];
        DWORD n = 0, w = 0;
        while (ReadFile(in, buf, sizeof(buf), &n, nullptr) && n > 0) WriteFile(out, buf, n, &w, nullptr);
      }
      CloseHandle(out);
    }
    CloseHandle(in);
  } while (FindNextFileW(f, &fd));
  FindClose(f);
}

// 「--log-mirror <本机拷贝文件夹> <管理员进程句柄>」：普通权限、无窗口，每 2 秒把日志拷回本程序所在文件夹，管理员那边退出后再拷最后一次就结束
int RunLogMirror(const std::wstring& local_dir, HANDLE elevated, std::wstring dst_logs) {
  FILETIME since;
  GetSystemTimeAsFileTime(&since);
  ULARGE_INTEGER u{since.dwLowDateTime, since.dwHighDateTime};
  u.QuadPart -= 30ULL * 10'000'000;  // 往前放 30 秒，防止时钟粒度漏掉刚建的文件
  since = {u.LowPart, u.HighPart};
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring my_dir = self;
  my_dir = my_dir.substr(0, my_dir.find_last_of(L'\\'));
  const std::wstring name = L"\\logs-" + PcName();
  for (;;) {
    const bool done = !elevated || WaitForSingleObject(elevated, 2000) != WAIT_TIMEOUT;
    if (done) Sleep(3000);  // 等服务、子进程把最后几行写完
    MirrorLogs(local_dir + name, dst_logs.empty() ? my_dir + name : dst_logs, since);
    if (done) break;
  }
  return 0;
}

// 设置存在 %APPDATA%\RemoteControl\settings.ini（换版本、换文件夹都还在）
std::wstring IniPath() {
  wchar_t* appdata = nullptr;
  std::wstring dir = L".";
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) dir = appdata;
  CoTaskMemFree(appdata);
  dir += L"\\RemoteControl";
  CreateDirectoryW(dir.c_str(), nullptr);
  const std::wstring path = dir + L"\\settings.ini";
  // ini 文件开头有 UTF-16 BOM，Windows 才按 Unicode 读写；否则按系统 ANSI 代码页存，中文电脑名可能变成「??」。
  // 新建时就写 BOM；以前的 ANSI 文件转换一次
  static bool checked = false;
  if (!checked) {
    checked = true;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    std::string raw;
    if (f != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER sz{};
      GetFileSizeEx(f, &sz);
      raw.resize(static_cast<size_t>(sz.QuadPart));
      DWORD got = 0;
      if (!raw.empty()) ReadFile(f, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr);
      raw.resize(got);
      CloseHandle(f);
    }
    const bool has_bom = raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE;
    if (!has_bom) {
      std::wstring w;
      if (!raw.empty()) {
        const int n = MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
        w.resize(n);
        MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()), w.data(), n);
      }
      HANDLE o = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
      if (o != INVALID_HANDLE_VALUE) {
        DWORD put = 0;
        const wchar_t bom = 0xFEFF;
        WriteFile(o, &bom, sizeof(bom), &put, nullptr);
        if (!w.empty()) WriteFile(o, w.data(), static_cast<DWORD>(w.size() * sizeof(wchar_t)), &put, nullptr);
        CloseHandle(o);
      }
    }
  }
  return path;
}
std::wstring IniGet(const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
  wchar_t buf[1024];
  GetPrivateProfileStringW(sec, key, def, buf, 1024, IniPath().c_str());
  return buf;
}
void IniSet(const wchar_t* sec, const wchar_t* key, const std::wstring& v) {
  WritePrivateProfileStringW(sec, key, v.c_str(), IniPath().c_str());
}
void IniDel(const wchar_t* sec, const wchar_t* key) { WritePrivateProfileStringW(sec, key, nullptr, IniPath().c_str()); }

std::wstring GetText(HWND h) {
  int n = GetWindowTextLengthW(h);
  std::wstring s(n, L'\0');
  GetWindowTextW(h, s.data(), n + 1);
  s.erase(0, s.find_first_not_of(L" \t"));
  s.erase(s.find_last_not_of(L" \t") + 1);
  return s;
}

HWND Item(int id) { return GetDlgItem(g_wnd, id); }

// 自绘开关的状态（代替 BM_GETCHECK / BM_SETCHECK）
std::map<int, bool> g_checked;
bool Checked(int id) {
  auto it = g_checked.find(id);
  return it != g_checked.end() && it->second;
}
void SetChecked(int id, bool v) {
  g_checked[id] = v;
  if (HWND c = Item(id)) InvalidateRect(c, nullptr, FALSE);
}
std::wstring g_status_text = L"○ 未开启";  // 被控状态（画在「开始被控」按钮右边）
bool g_status_on = false;
std::vector<std::wstring> g_recent;  // 最近连接（卡片）
struct Addr {
  std::wstring ip, name;
};
std::vector<Addr> g_addrs;  // 本机地址，第一个最推荐
void UpdateRecentCards();

// 本机 IPv4 地址和网卡名，按推荐程度排序：Tailscale（100.64~100.127）> 192.168 > 其他内网 > 其他
std::vector<Addr> LocalAddrList() {
  ULONG len = 16 * 1024;
  std::vector<uint8_t> buf(len);
  auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  constexpr ULONG kFlags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  ULONG r = GetAdaptersAddresses(AF_INET, kFlags, nullptr, aa, &len);
  if (r == ERROR_BUFFER_OVERFLOW) {
    buf.resize(len);
    aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    r = GetAdaptersAddresses(AF_INET, kFlags, nullptr, aa, &len);
  }
  if (r != NO_ERROR) return {};
  std::vector<std::pair<int, Addr>> v;
  for (auto* a = aa; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
      const uint8_t* b = reinterpret_cast<const uint8_t*>(&sin->sin_addr);
      if (b[0] == 169 && b[1] == 254) continue;  // 自动私有地址，没用
      int rank = 3;
      if (b[0] == 100 && b[1] >= 64 && b[1] < 128) rank = 0;
      else if (b[0] == 192 && b[1] == 168) rank = 1;
      else if (b[0] == 10 || (b[0] == 172 && b[1] >= 16 && b[1] < 32)) rank = 2;
      v.push_back({rank, {std::format(L"{}.{}.{}.{}", b[0], b[1], b[2], b[3]), a->FriendlyName ? a->FriendlyName : L""}});
    }
  }
  std::stable_sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
  std::vector<Addr> out;
  for (auto& e : v) out.push_back(std::move(e.second));
  return out;
}

void ShowPage(int page) {
  g_page = page;
  g_host_page = page == kPageHost;
  for (HWND h : g_client_ctrls) ShowWindow(h, page == kPageClient ? SW_SHOW : SW_HIDE);
  for (HWND h : g_host_ctrls) ShowWindow(h, page == kPageHost ? SW_SHOW : SW_HIDE);
  for (HWND h : g_keys_ctrls) ShowWindow(h, page == kPageKeys ? SW_SHOW : SW_HIDE);
  UpdateRecentCards();
  if (g_host_page) g_addrs = LocalAddrList();
  for (int id : {kTabClient, kTabHost, kTabKeys}) InvalidateRect(Item(id), nullptr, FALSE);
  InvalidateRect(g_wnd, nullptr, FALSE);
  IniSet(L"ui", L"page", page == kPageHost ? L"host" : page == kPageKeys ? L"keys" : L"client");
}

// ---- 系统服务方式（管理员时用）----
// VMware 的虚拟机画面是系统级（vmware-vmx.exe，完整性 0x4000），管理员权限的模拟点击也进不去。
// 管理员时把 rc-host 注册成服务（LocalSystem），服务再在当前桌面以 SYSTEM 身份运行被控端——市面远程软件都是这么做的
constexpr wchar_t kServiceName[] = L"RemoteControlHost";
bool g_service_mode = false;  // 当前这次被控是不是用服务方式开的

DWORD ServiceState() {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return 0;
  DWORD state = 0;
  if (SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS)) {
    SERVICE_STATUS st{};
    if (QueryServiceStatus(svc, &st)) state = st.dwCurrentState;
    CloseServiceHandle(svc);
  }
  CloseServiceHandle(scm);
  return state;
}

void StopHostService() {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return;
  if (SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS)) {
    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 50 && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED; ++i) Sleep(100);
    CloseServiceHandle(svc);
  }
  CloseServiceHandle(scm);
}

// 注册（或更新参数）并启动服务。失败返回错误说明，成功返回空
std::wstring StartHostService(const std::wstring& exe_dir, const std::wstring& args,
                              DWORD start_type = SERVICE_DEMAND_START) {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (!scm) return std::format(L"打开服务管理器失败，错误代码 {}", GetLastError());
  const std::wstring bin = L"\"" + exe_dir + L"\\rc-host.exe\" --service " + args;
  SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
  if (svc) {
    SERVICE_STATUS st{};
    if (QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED) {
      ControlService(svc, SERVICE_CONTROL_STOP, &st);
      for (int i = 0; i < 50 && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED; ++i) Sleep(100);
    }
    ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, start_type, SERVICE_NO_CHANGE, bin.c_str(), nullptr, nullptr,
                         nullptr, nullptr, nullptr, L"BlinkDesk 被控端");
  } else {
    svc = CreateServiceW(scm, kServiceName, L"BlinkDesk 被控端", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                         start_type, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr,
                         nullptr);
    if (!svc) {
      const DWORD e = GetLastError();
      CloseServiceHandle(scm);
      return std::format(L"注册服务失败，错误代码 {}", e);
    }
  }
  {
    // 登录的用户（交互用户）可以启动 / 停止这个服务，但不能改它的配置。
    // 这样只在第一次（和换新版本时）要管理员确认，之后普通权限点「开始被控」「停止被控」也是系统服务方式。
    // 服务程序在 %ProgramData%\RemoteControl\bin（只许 SYSTEM / 管理员改），参数固定，普通用户换不了要运行的东西
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLCSWRPWPLORC;;;IU)(A;;CCLCSWLOCRRC;;;SU)",
            SDDL_REVISION_1, &sd, nullptr)) {
      SetServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, sd);
      LocalFree(sd);
    }
    SC_ACTION acts[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW fa{};
    fa.dwResetPeriod = 3600;
    fa.cActions = 3;
    fa.lpsaActions = acts;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);  // 被控端服务意外退出：自动拉起
    SERVICE_DESCRIPTIONW desc{const_cast<wchar_t*>(L"BlinkDesk 的被控端。开启「开机自动启动」后开机即运行，在本程序界面里关闭。")};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
  }
  std::wstring err;
  if (!StartServiceW(svc, 0, nullptr)) err = std::format(L"启动服务失败，错误代码 {}", GetLastError());
  CloseServiceHandle(svc);
  CloseServiceHandle(scm);
  return err;
}

bool HostRunning();

// 停掉被控端，不管是服务方式还是直接运行的
void StopHostAny() {
  if (g_service_mode) {
    StopHostService();
    g_service_mode = false;
  } else if (g_host_proc && WaitForSingleObject(g_host_proc, 0) == WAIT_TIMEOUT) {
    g_host_stopping = true;
    TerminateProcess(g_host_proc, 0);
  }
}

bool HostRunning() {
  if (g_service_mode) {
    const DWORD s = ServiceState();
    return s == SERVICE_RUNNING || s == SERVICE_START_PENDING;
  }
  return g_host_proc && WaitForSingleObject(g_host_proc, 0) == WAIT_TIMEOUT;
}

void UpdateHostStatus() {
  const bool on = HostRunning();
  if (!on && g_host_proc) {
    // 被控端刚启动就退出了：告诉用户原因，别让控制端那边干等黑屏
    DWORD code = 0;
    GetExitCodeProcess(g_host_proc, &code);
    const bool early = GetTickCount64() - g_host_started_ms < 8000 && !g_host_stopping;
    CloseHandle(g_host_proc);
    g_host_proc = nullptr;
    if (early) {
      std::wstring why = code == 2 ? L"端口被占用，可能还开着一个旧的被控端，先关掉它。"
                                   : std::format(L"被控端意外退出，错误代码 {}。", code);
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"被控没能开启", why);
    }
  }
  g_host_stopping = false;
  const std::wstring st = on ? (g_service_mode ? L"● 被控中" : L"● 等待连接中") : L"○ 未开启";
  if (st != g_status_text || on != g_status_on) {
    g_status_text = st;
    g_status_on = on;
    SetWindowTextW(Item(kStartHost), on ? L"停止被控" : L"开始被控");
    InvalidateRect(Item(kStartHost), nullptr, FALSE);
    InvalidateRect(g_wnd, nullptr, FALSE);
  }
  if (g_tray_added) {
    wcscpy_s(g_tray.szTip, on ? L"BlinkDesk · 被控中" : L"BlinkDesk");
    Shell_NotifyIconW(NIM_MODIFY, &g_tray);
  }
}

bool Launch(const std::wstring& exe, const std::wstring& args, HANDLE* proc_out) {
  std::wstring path = ExeDir() + L"\\" + exe;
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Error, L"缺少程序文件", L"找不到 " + exe + L"，可能被杀毒软件隔离了。");
    return false;
  }
  std::wstring cmd = L"\"" + path + L"\" " + args;
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, ExeDir().c_str(), &si,
                      &pi)) {
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Error, L"启动失败", std::format(L"{} 没能启动，错误代码 {}。", exe, GetLastError()));
    return false;
  }
  CloseHandle(pi.hThread);
  if (proc_out) *proc_out = pi.hProcess;
  else CloseHandle(pi.hProcess);
  return true;
}

// ---- 设备码连接----
auth::DeviceCreds g_creds;  // 本机的设备码和连接密码（%ProgramData%\RemoteControl\host.ini，被控端读同一份）
bool g_creds_saved = true;
bool g_resolving = false;

// 历史里存「设备码（9 位数字）」或「地址」；显示时设备码按 3 位一组
std::wstring Display(const std::wstring& entry) {
  uint32_t id = 0;
  return auth::ParseId(entry, &id) ? auth::FormatId(id) : entry;
}
std::wstring Normalize(const std::wstring& input) {
  uint32_t id = 0;
  return auth::ParseId(input, &id) ? std::to_wstring(id) : input;
}

// 记住的密码：Windows DPAPI 加密（只有本机这个用户能解开），十六进制存在 settings.ini 的 [passwords]
std::wstring Protect(const std::wstring& s) {
  DATA_BLOB in{static_cast<DWORD>(s.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(const_cast<wchar_t*>(s.data()))};
  DATA_BLOB out{};
  if (!CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return L"";
  std::wstring hex;
  for (DWORD i = 0; i < out.cbData; ++i) hex += std::format(L"{:02x}", out.pbData[i]);
  LocalFree(out.pbData);
  return hex;
}
std::wstring Unprotect(const std::wstring& hex) {
  std::vector<BYTE> b;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) b.push_back(static_cast<BYTE>(wcstoul(hex.substr(i, 2).c_str(), nullptr, 16)));
  DATA_BLOB in{static_cast<DWORD>(b.size()), b.data()};
  DATA_BLOB out{};
  if (b.empty() || !CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return L"";
  std::wstring s(reinterpret_cast<wchar_t*>(out.pbData), out.cbData / sizeof(wchar_t));
  LocalFree(out.pbData);
  return s;
}
// 地址框换了内容：有记住的密码就填上（clear=true 时没记住就清空，避免拿上一台的密码去连）
void FillRememberedPassword(const std::wstring& entry, bool clear) {
  const std::wstring pw = Unprotect(IniGet(L"passwords", Normalize(entry).c_str(), L""));
  if (pw.empty() && !clear) return;
  SetWindowTextW(Item(kPassword), pw.c_str());
  SetChecked(kRememberPw, !pw.empty() || Checked(kRememberPw));
}

void FillHistory(const std::wstring& current) {
  HWND cb = Item(kHostCombo);
  SendMessageW(cb, CB_RESETCONTENT, 0, 0);
  g_recent.clear();
  std::wstring hist = IniGet(L"client", L"history", L"");
  size_t i = 0;
  while (i < hist.size()) {
    size_t j = hist.find(L'|', i);
    std::wstring h = hist.substr(i, j == std::wstring::npos ? std::wstring::npos : j - i);
    if (!h.empty()) {
      SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Display(h).c_str()));
      if (g_recent.size() < 4) g_recent.push_back(h);
    }
    if (j == std::wstring::npos) break;
    i = j + 1;
  }
  SetWindowTextW(cb, Display(current).c_str());
  UpdateRecentCards();
  InvalidateRect(g_wnd, nullptr, FALSE);
}

struct Found {
  std::wstring entry;  // 用户填的（规范化后）：9 位设备码或地址
  bool is_id = false;
  uint32_t want_id = 0;
  std::wstring password;
  int screens_sel = 0;  // 0 = 自动（按对方屏幕数）
  bool fullscreen = false, remember = false, clipboard = true;
  // 查找结果
  bool ok = false;
  std::wstring ip, name;
  uint16_t port = rc::wire::kDefaultPort;
  int screens = 0;
  uint32_t device_id = 0;  // 对方回的设备码（按地址连时，记录改记成设备码）
  uint32_t host_build = 0;
};

// Tailscale 网络里各台电脑的地址（tailscale status --json）。没装 Tailscale 就是空的
std::vector<std::string> TailscalePeers() {
  wchar_t* pf = nullptr;
  std::wstring exe;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf))) exe = std::wstring(pf) + L"\\Tailscale\\tailscale.exe";
  CoTaskMemFree(pf);
  if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return {};
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{sizeof(si)};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = wr;
  PROCESS_INFORMATION pi{};
  std::wstring cmd = L"\"" + exe + L"\" status --json";
  std::string out;
  if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    CloseHandle(wr);
    wr = nullptr;
    const ULONGLONG t0 = GetTickCount64();
    char buf[4096];
    for (;;) {
      DWORD avail = 0;
      if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;  // 进程退出且读完了
      if (avail) {
        DWORD n = 0;
        if (!ReadFile(rd, buf, sizeof(buf), &n, nullptr) || n == 0) break;
        out.append(buf, n);
        continue;
      }
      if (GetTickCount64() - t0 > 3000) {
        TerminateProcess(pi.hProcess, 1);
        break;
      }
      Sleep(20);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  if (wr) CloseHandle(wr);
  CloseHandle(rd);
  std::vector<std::string> ips;
  static const std::regex re(R"re("TailscaleIPs"\s*:\s*\[\s*"(\d+\.\d+\.\d+\.\d+)")re");
  for (std::sregex_iterator it(out.begin(), out.end(), re), end; it != end; ++it) ips.push_back((*it)[1].str());
  return ips;
}

// 本机每个网段的广播地址（网络字节序），外加 255.255.255.255
std::vector<uint32_t> BroadcastAddrs() {
  std::vector<uint32_t> v{INADDR_BROADCAST};
  ULONG len = 16 * 1024;
  std::vector<uint8_t> buf(len);
  auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  constexpr ULONG kFlags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  if (GetAdaptersAddresses(AF_INET, kFlags, nullptr, aa, &len) == ERROR_BUFFER_OVERFLOW) {
    buf.resize(len);
    aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, kFlags, nullptr, aa, &len) != NO_ERROR) return v;
  }
  for (auto* a = aa; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
      const uint8_t* b = reinterpret_cast<const uint8_t*>(&sin->sin_addr);
      if ((b[0] == 169 && b[1] == 254) || u->OnLinkPrefixLength < 8 || u->OnLinkPrefixLength > 30) continue;
      const uint32_t host = ntohl(sin->sin_addr.s_addr), mask = ~0u << (32 - u->OnLinkPrefixLength);
      v.push_back(htonl(host | ~mask));
    }
  }
  return v;
}

// 别的组网工具（ZeroTier、EasyTier、蒲公英……）不一定转发广播，也没有 Tailscale 那样的「列出各台」命令。
// 它们的虚拟网卡一般没有网关、网段不大：把网段里的地址挨个问一遍（最多 2048 个，每个包几十字节），再加上系统邻居表里最近打过交道的
std::vector<uint32_t> VpnTargets() {
  const auto nets = rc::net::LocalNets();
  std::vector<uint32_t> v = rc::net::SweepTargets(nets, 2048);
  for (uint32_t a : rc::net::NeighborAddrs(nets)) v.push_back(a);
  return v;
}

// 后台线程：按设备码（广播 + Tailscale 各台 + 上次的地址）或按地址找对方，结果发回界面线程
void ResolveThread(Found* f) {
  rc::InitWinsock();
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BOOL yes = TRUE;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
  sockaddr_in any{};
  any.sin_family = AF_INET;
  bind(s, reinterpret_cast<sockaddr*>(&any), sizeof(any));
  std::vector<uint32_t> targets;
  auto add = [&](const std::wstring& host) {
    if (host.empty()) return;
    addrinfoW hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (GetAddrInfoW(host.c_str(), nullptr, &hints, &res) == 0) {
      for (auto* r = res; r; r = r->ai_next) targets.push_back(reinterpret_cast<sockaddr_in*>(r->ai_addr)->sin_addr.s_addr);
      FreeAddrInfoW(res);
    }
  };
  if (f->is_id) {
    add(IniGet(L"addr", f->entry.c_str(), L""));  // 上次在哪找到的
    for (uint32_t b : BroadcastAddrs()) targets.push_back(b);
    for (uint32_t a : VpnTargets()) targets.push_back(a);
  } else {
    add(f->entry);
  }
  uint32_t seq = 1;
  auto send_all = [&] {
    for (uint32_t ip : targets) {
      sockaddr_in to{};
      to.sin_family = AF_INET;
      to.sin_port = htons(rc::wire::kDefaultPort);
      to.sin_addr.s_addr = ip;
      rc::PacketWriter pw(rc::wire::MsgType::Discover, seq++, 0);
      pw.Put(rc::wire::DiscoverMsg{f->is_id ? f->want_id : 0});
      sendto(s, reinterpret_cast<const char*>(pw.data()), static_cast<int>(pw.size()), 0, reinterpret_cast<sockaddr*>(&to),
             sizeof(to));
    }
  };
  send_all();
  bool ts_done = !f->is_id;
  const ULONGLONG t0 = GetTickCount64(), limit = f->is_id ? 4000 : 1500;
  ULONGLONG last_send = t0, found_at = 0;
  int best_rank = 99;
  for (;;) {
    if (!ts_done) {  // 局域网广播先发出去，再慢慢问 Tailscale（几百毫秒）
      ts_done = true;
      for (const auto& ip : TailscalePeers()) add(std::wstring(ip.begin(), ip.end()));
      send_all();
      last_send = GetTickCount64();
    }
    const ULONGLONG now = GetTickCount64();
    if ((found_at && now - found_at > 250) || now - t0 > limit) break;
    if (now - last_send > 700) {
      send_all();
      last_send = now;
    }
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s, &rs);
    timeval tv{0, 50'000};
    if (select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
    uint8_t buf[512];
    sockaddr_in from{};
    int fl = sizeof(from);
    const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n < static_cast<int>(sizeof(rc::wire::Header) + sizeof(rc::wire::DiscoverReplyMsg)) || !rc::wire::ValidHeader(buf, n))
      continue;
    if (reinterpret_cast<const rc::wire::Header*>(buf)->type != rc::wire::MsgType::DiscoverReply) continue;
    rc::wire::DiscoverReplyMsg r;
    std::memcpy(&r, buf + sizeof(rc::wire::Header), sizeof(r));
    if (f->is_id && r.device_id != f->want_id) continue;
    // 同时从局域网和 Tailscale 回了：优先局域网（不绕路）
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&from.sin_addr);
    int rank = 2;
    if (b[0] == 127) rank = 3;
    else if (b[0] == 100 && b[1] >= 64 && b[1] < 128) rank = 1;
    else if (b[0] == 10 || (b[0] == 192 && b[1] == 168) || (b[0] == 172 && b[1] >= 16 && b[1] < 32)) rank = 0;
    if (!f->ok || rank < best_rank) {
      best_rank = rank;
      f->ok = true;
      f->ip = std::format(L"{}.{}.{}.{}", b[0], b[1], b[2], b[3]);
      f->port = r.port;
      f->screens = r.screens;
      r.name[31] = 0;
      f->name = r.name;
      f->device_id = r.device_id;
      f->host_build = r.host_build;
    }
    if (!found_at) found_at = now;
  }
  closesocket(s);
  if (!PostMessageW(g_wnd, kMsgResolved, 0, reinterpret_cast<LPARAM>(f))) delete f;
}

// ---- 连接记录 + 在线检测----
// 记录按「设备」存：用设备码连的就是设备码；用地址连、对方回了设备码的，也改记成设备码（地址记在 [addr]）。
// 每条记录还有对方电脑名 [names]、上次连接时间 [lasttime]。在线 = 对方的被控端开着、查找能找到。
std::vector<std::wstring> HistoryList() {
  std::vector<std::wstring> v;
  const std::wstring hist = IniGet(L"client", L"history", L"");
  size_t i = 0;
  while (i < hist.size()) {
    size_t j = hist.find(L'|', i);
    std::wstring h = hist.substr(i, j == std::wstring::npos ? std::wstring::npos : j - i);
    if (!h.empty() && std::find(v.begin(), v.end(), h) == v.end()) v.push_back(h);
    if (j == std::wstring::npos) break;
    i = j + 1;
  }
  return v;
}

void SaveHistoryList(const std::vector<std::wstring>& v) {
  std::wstring s;
  for (size_t i = 0; i < v.size() && i < static_cast<size_t>(kMaxHistory); ++i) s += (i ? L"|" : L"") + v[i];
  IniSet(L"client", L"history", s);
}

std::wstring NowText() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  return std::format(L"{}-{:02}-{:02} {:02}:{:02}", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}

// 在线状态：1 在线，0 不在线；没有 = 还没查过
std::map<std::wstring, int> g_online;
std::atomic<bool> g_probing{false};
HWND g_hist_wnd = nullptr;
void RefreshHistoryWindow();

struct ProbeResult {
  std::map<std::wstring, int> online;
  std::map<std::wstring, std::wstring> names, addrs;  // 顺便更新电脑名、地址
};

std::vector<uint32_t> BroadcastAddrs();
std::vector<std::string> TailscalePeers();
std::vector<uint32_t> VpnTargets();

// 后台查一遍所有记录在不在线：广播「谁都回」的查找 + 每条记录上次的地址 + Tailscale 各台（1 分钟问一次）
void ProbeThread(std::vector<std::wstring> entries) {
  static std::vector<std::string> ts_cache;
  static ULONGLONG ts_at = 0;
  if (ts_at == 0 || ts_cache.empty() || GetTickCount64() - ts_at > 60'000) {  // 上次没拿到就每次都再问
    ts_cache = TailscalePeers();
    ts_at = GetTickCount64();
  }
  rc::InitWinsock();
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BOOL yes = TRUE;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
  sockaddr_in any{};
  any.sin_family = AF_INET;
  bind(s, reinterpret_cast<sockaddr*>(&any), sizeof(any));
  std::vector<uint32_t> targets = BroadcastAddrs();
  // 地址记录可能是电脑名 / 带端口（「nas:47800」），以前只认纯 IP，这种记录永远显示不在线。
  // 这里是后台线程，查一下名字没关系；查到的 IP 记下来，回复从哪个 IP 来就对得上
  std::map<std::wstring, std::vector<std::wstring>> resolved;  // 记录 → 它对应的 IP
  auto add = [&](const std::wstring& entry_or_addr, const std::wstring& owner) {
    std::wstring host = entry_or_addr;
    if (host.empty()) return;
    if (const size_t c = host.rfind(L':'); c != std::wstring::npos && host.find(L':') == c) host = host.substr(0, c);
    IN_ADDR a{};
    if (InetPtonW(AF_INET, host.c_str(), &a) == 1) {
      targets.push_back(a.s_addr);
      if (!owner.empty()) resolved[owner].push_back(host);
      return;
    }
    if (owner.empty()) return;
    ADDRINFOW hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    ADDRINFOW* res = nullptr;
    if (GetAddrInfoW(host.c_str(), nullptr, &hints, &res) != 0) return;
    for (ADDRINFOW* p = res; p; p = p->ai_next) {
      const auto* sa = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
      targets.push_back(sa->sin_addr.s_addr);
      const uint8_t* b = reinterpret_cast<const uint8_t*>(&sa->sin_addr);
      resolved[owner].push_back(std::format(L"{}.{}.{}.{}", b[0], b[1], b[2], b[3]));
    }
    FreeAddrInfoW(res);
  };
  for (const auto& e : entries) {
    uint32_t id = 0;
    if (auth::ParseId(e, &id)) add(IniGet(L"addr", e.c_str(), L""), L"");
    else add(e, e);
  }
  for (const auto& ip : ts_cache) add(std::wstring(ip.begin(), ip.end()), L"");
  for (uint32_t a : VpnTargets()) targets.push_back(a);  // 别的组网工具里的电脑
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  auto send_all = [&] {
    uint32_t seq = 1;
    for (uint32_t ip : targets) {
      sockaddr_in to{};
      to.sin_family = AF_INET;
      to.sin_port = htons(rc::wire::kDefaultPort);
      to.sin_addr.s_addr = ip;
      rc::PacketWriter pw(rc::wire::MsgType::Discover, seq++, 0);
      pw.Put(rc::wire::DiscoverMsg{0});
      sendto(s, reinterpret_cast<const char*>(pw.data()), static_cast<int>(pw.size()), 0, reinterpret_cast<sockaddr*>(&to),
             sizeof(to));
    }
  };
  std::map<uint32_t, std::pair<std::wstring, std::wstring>> by_id;  // 设备码 → (地址, 电脑名)
  std::map<std::wstring, std::pair<uint32_t, std::wstring>> by_ip;  // 地址 → (设备码, 电脑名)
  send_all();
  const ULONGLONG t0 = GetTickCount64();
  // 等 2.5 秒、补发两次（0.7 秒、1.5 秒）。以前只等 1.5 秒：走 Tailscale 中转时第一个来回常常就要一两秒
  int resent = 0;
  while (GetTickCount64() - t0 < 2500) {
    if ((resent == 0 && GetTickCount64() - t0 > 700) || (resent == 1 && GetTickCount64() - t0 > 1500)) {  // UDP 可能丢
      send_all();
      ++resent;
    }
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s, &rs);
    timeval tv{0, 50'000};
    if (select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
    uint8_t buf[512];
    sockaddr_in from{};
    int fl = sizeof(from);
    const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n < static_cast<int>(sizeof(rc::wire::Header) + sizeof(rc::wire::DiscoverReplyMsg)) || !rc::wire::ValidHeader(buf, n))
      continue;
    if (reinterpret_cast<const rc::wire::Header*>(buf)->type != rc::wire::MsgType::DiscoverReply) continue;
    rc::wire::DiscoverReplyMsg r;
    std::memcpy(&r, buf + sizeof(rc::wire::Header), sizeof(r));
    r.name[31] = 0;
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&from.sin_addr);
    const std::wstring ip = std::format(L"{}.{}.{}.{}", b[0], b[1], b[2], b[3]);
    if (!by_id.count(r.device_id) || (b[0] != 100 && b[0] != 127)) by_id[r.device_id] = {ip, r.name};  // 局域网地址优先
    by_ip[ip] = {r.device_id, r.name};
  }
  closesocket(s);
  auto* res = new ProbeResult;
  for (const auto& e : entries) {
    uint32_t id = 0;
    if (auth::ParseId(e, &id)) {
      auto it = by_id.find(id);
      res->online[e] = it != by_id.end() ? 1 : 0;
      if (it != by_id.end()) {
        res->addrs[e] = it->second.first;
        if (!it->second.second.empty()) res->names[e] = it->second.second;
      }
    } else {
      auto it = by_ip.find(e);
      for (const auto& ip : resolved[e])
        if (it == by_ip.end()) it = by_ip.find(ip);
      res->online[e] = it != by_ip.end() ? 1 : 0;
      if (it != by_ip.end() && !it->second.second.empty()) res->names[e] = it->second.second;
    }
  }
  if (!PostMessageW(g_wnd, kMsgOnline, 0, reinterpret_cast<LPARAM>(res))) delete res;
}

void StartProbe() {
  if (g_probing.exchange(true)) return;
  std::thread(ProbeThread, HistoryList()).detach();
}

void OnProbeResult(ProbeResult* raw) {
  std::unique_ptr<ProbeResult> r(raw);
  g_probing = false;
  // 收到回复马上算在线；没回复要连着两次（约 16 秒）才改成「不在线」——UDP 偶尔丢一轮，
  // 以前一轮没回就显示不在线，状态来回跳
  static std::map<std::wstring, int> misses;
  const auto before = g_online;
  for (const auto& [e, on] : r->online) {
    if (on) {
      g_online[e] = 1;
      misses[e] = 0;
    } else if (++misses[e] >= 2) {
      g_online[e] = 0;
    }
  }
  bool changed = before != g_online;
  for (const auto& [e, n] : r->names) {
    if (IniGet(L"names", e.c_str(), L"") != n) {
      IniSet(L"names", e.c_str(), n);
      changed = true;
    }
  }
  for (const auto& [e, a] : r->addrs) IniSet(L"addr", e.c_str(), a);
  if (changed) {
    for (int i = 0; i < 4; ++i) InvalidateRect(Item(kRecent0 + i), nullptr, FALSE);
    RefreshHistoryWindow();
  }
}

std::wstring OnlineText(const std::wstring& e) {
  auto it = g_online.find(e);
  if (it == g_online.end()) return L"…";
  return it->second ? L"● 在线" : L"不在线";
}

void OnConnect() {
  if (g_resolving) return;
  const std::wstring input = GetText(Item(kHostCombo));
  if (input.empty()) {
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"还没填设备码", L"填上对方的 9 位设备码。");
    return;
  }
  auto f = std::make_unique<Found>();
  f->entry = Normalize(input);
  f->is_id = auth::ParseId(input, &f->want_id);
  if (!f->is_id && input.find_first_not_of(L"0123456789 -") == std::wstring::npos) {
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"设备码不对", L"设备码是 9 位数字，再核对一下。");
    return;
  }
  f->password = auth::NormalizePassword(GetText(Item(kPassword)));
  if (f->password.empty()) {
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"还没填密码", L"填上对方的连接密码。");
    SetFocus(Item(kPassword));
    return;
  }
  // 没有「屏幕数量」「全屏打开」「同步剪贴板」选项：对方几块屏就开几块、窗口打开、剪贴板一直同步
  f->screens_sel = 0;
  f->fullscreen = false;
  f->remember = Checked(kRememberPw);
  f->clipboard = true;
  g_resolving = true;
  SetWindowTextW(Item(kConnect), f->is_id ? L"查找中…" : L"连接中…");
  EnableWindow(Item(kConnect), FALSE);
  std::thread(ResolveThread, f.release()).detach();
}

void OnResolved(Found* raw) {
  std::unique_ptr<Found> f(raw);
  g_resolving = false;
  SetWindowTextW(Item(kConnect), L"连接");
  EnableWindow(Item(kConnect), TRUE);
  if (f->is_id && !f->ok) {
    g_online[f->entry] = 0;
    UpdateRecentCards();
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"对方不在线",
                   std::format(L"找不到 {}。请让对方打开 BlinkDesk 并开始被控。", Display(f->entry)));
    return;
  }
  if (!f->ok) {  // 按地址连，对方没回：不在线（以前会直接打开黑屏窗口一直转圈）
    g_online[f->entry] = 0;
    UpdateRecentCards();
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"对方不在线",
                   std::format(L"{} 现在连不上。请让对方打开 BlinkDesk 并开始被控。", Display(f->entry)));
    return;
  }
  if (f->host_build != 0 && f->host_build < 28) {
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"对方版本太旧",
                   std::format(L"「{}」的 BlinkDesk 太旧，请对方换成新版本。", f->name.empty() ? Display(f->entry) : f->name));
    return;
  }
  // 按地址连上的，改记成对方的设备码：记录里显示电脑名，对方换了地址下次也能找到
  if (!f->is_id && f->device_id >= 100'000'000u) {
    const std::wstring id = std::to_wstring(f->device_id);
    if (f->remember) IniSet(L"passwords", id.c_str(), Protect(f->password));
    auto v = HistoryList();
    v.erase(std::remove(v.begin(), v.end(), f->entry), v.end());
    SaveHistoryList(v);
    for (const wchar_t* sec : {L"names", L"addr", L"lasttime", L"passwords"}) IniDel(sec, f->entry.c_str());
    f->entry = id;
    f->is_id = true;
  }
  g_online[f->entry] = 1;
  IniSet(L"lasttime", f->entry.c_str(), NowText());
  const std::wstring ip = f->ok ? f->ip : f->entry;
  // 屏幕数：「自动」= 对方有几块开几块；手动选的多于对方的，按对方的来
  int screens = f->screens_sel <= 0 ? (f->ok && f->screens > 0 ? f->screens : 1) : f->screens_sel;
  if (f->ok && f->screens > 0) screens = std::min(screens, f->screens);
  // 记住：最近用过的放最前，最多 kMaxHistory 台
  {
    auto v = HistoryList();
    v.erase(std::remove(v.begin(), v.end(), f->entry), v.end());
    v.insert(v.begin(), f->entry);
    SaveHistoryList(v);
  }
  IniSet(L"client", L"last", f->entry);
  if (f->ok && !f->name.empty()) IniSet(L"names", f->entry.c_str(), f->name);
  if (f->ok && f->is_id) IniSet(L"addr", f->entry.c_str(), f->ip);
  if (f->remember) IniSet(L"passwords", f->entry.c_str(), Protect(f->password));
  else IniDel(L"passwords", f->entry.c_str());
  FillHistory(f->entry);
  RefreshHistoryWindow();
  std::wstring args = ip + std::format(L" --port {} --screens {}", f->port, screens) + (f->fullscreen ? L" --fullscreen" : L"") +
                     (f->clipboard ? L"" : L" --no-clipboard");
  // 密码用环境变量传给 rc-client，不出现在命令行（任务管理器里看得到命令行）
  SetEnvironmentVariableW(L"RC_PASSWORD", f->password.c_str());
  const bool ok = Launch(L"rc-client.exe", args, nullptr);
  SetEnvironmentVariableW(L"RC_PASSWORD", nullptr);
  if (ok) ShowWindow(g_wnd, SW_MINIMIZE);
}

// ---- 开机自动被控（无人值守，内部版本 29）----
// 系统服务改成「自动启动」：开机后不用登录、不用打开界面就能被控（登录界面也能看到、能操作，见 rc-host 的 FollowInputDesktop）。
// 服务程序拷一份到 %ProgramData%\RemoteControl\bin 再运行：原来的程序可能在网络盘（开机时 SYSTEM 访问不到）、
// 也可能被换成新版本时正在运行而拷不进去。以管理员打开新版本界面时，发现那份是旧的就自动换掉。
std::wstring ServiceBinDir() { return auth::ConfigDir() + L"\\bin"; }

bool AutoStartEnabled() {
  bool on = false;
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return false;
  if (SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_CONFIG)) {
    DWORD need = 0;
    QueryServiceConfigW(svc, nullptr, 0, &need);
    std::vector<uint8_t> buf(need ? need : 1);
    auto* qc = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
    if (need && QueryServiceConfigW(svc, qc, need, &need)) on = qc->dwStartType == SERVICE_AUTO_START;
    CloseServiceHandle(svc);
  }
  CloseServiceHandle(scm);
  return on;
}

constexpr wchar_t kOpenH264Dll[] = L"openh264-2.4.1-win64.dll";

// 程序文件夹里的文件和服务那份是不是一样（大小 + 修改时间）。src 不存在算一样（没有要拷的）
bool SameFile(const std::wstring& name) {
  WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
  if (!GetFileAttributesExW((ExeDir() + L"\\" + name).c_str(), GetFileExInfoStandard, &a)) return true;
  if (!GetFileAttributesExW((ServiceBinDir() + L"\\" + name).c_str(), GetFileExInfoStandard, &b)) return false;
  return a.nFileSizeLow == b.nFileSizeLow && CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0;
}

// 服务那份是最新的：被控端一样；用户后来才放进程序文件夹的 OpenH264 也要带过去
bool ServiceBinCurrent() { return SameFile(L"rc-host.exe") && SameFile(kOpenH264Dll); }

bool CopyToServiceBin() {
  const std::wstring dst = ServiceBinDir();
  CreateDirectoryW(dst.c_str(), nullptr);
  // 这里的程序开机时以 SYSTEM 身份运行：只许 SYSTEM、管理员改，普通用户只能读和运行
  // （否则任何能登录这台电脑的人都能换掉 rc-host.exe 拿到 SYSTEM 权限）。覆盖继承来的「交互用户可写」
  PSECURITY_DESCRIPTOR sd = nullptr;
  bool acl_ok = false;
  if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)",
                                                           SDDL_REVISION_1, &sd, nullptr)) {
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted))
      acl_ok = SetNamedSecurityInfoW(const_cast<wchar_t*>(dst.c_str()), SE_FILE_OBJECT,
                                     DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl,
                                     nullptr) == ERROR_SUCCESS;
    LocalFree(sd);
  }
  if (!acl_ok) return false;
  bool ok = CopyFileW((ExeDir() + L"\\rc-host.exe").c_str(), (dst + L"\\rc-host.exe").c_str(), FALSE) != 0;
  // OpenH264 可以没有（公开发布包不带，Cisco 的许可要求用户自己下载）：有 NVIDIA 显卡时用不到。有就带过去，没有不算失败
  const std::wstring h264 = ExeDir() + L"\\" + kOpenH264Dll;
  if (GetFileAttributesW(h264.c_str()) != INVALID_FILE_ATTRIBUTES)
    ok = CopyFileW(h264.c_str(), (dst + L"\\" + kOpenH264Dll).c_str(), FALSE) && ok;
  // 没网时用户手动放的虚拟屏驱动安装包：被控端从这里运行，也要带过去
  const std::wstring vdd = ExeDir() + L"\\drivers\\parsec-vdd-0.41.0.0.exe";
  if (GetFileAttributesW(vdd.c_str()) != INVALID_FILE_ATTRIBUTES) {
    CreateDirectoryW((dst + L"\\drivers").c_str(), nullptr);
    CopyFileW(vdd.c_str(), (dst + L"\\drivers\\parsec-vdd-0.41.0.0.exe").c_str(), FALSE);
  }
  return ok;
}

// ---- 开始 / 停止被控----
// 没有单独的「以管理员身份运行」设置。被控端一律用系统服务方式（SYSTEM 身份，VMware、任务管理器都能点）：
// 第一次（或换了新版本）要管理员装一次服务（Windows 弹窗确认）；装好后服务开放给登录用户启动 / 停止，普通权限也直接用它
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunName[] = L"RemoteControl";

// 服务装好了、是这个版本、参数是干净的（旧版本装的可能带 --virtual）
bool ServiceUsable() {
  bool ok = false;
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return false;
  if (SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_CONFIG)) {
    DWORD need = 0;
    QueryServiceConfigW(svc, nullptr, 0, &need);
    std::vector<uint8_t> buf(need ? need : 1);
    auto* qc = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
    if (need && QueryServiceConfigW(svc, qc, need, &need) && qc->lpBinaryPathName) {
      const std::wstring bin = qc->lpBinaryPathName;
      ok = bin.find(L"--virtual") == std::wstring::npos && bin.find(ServiceBinDir()) != std::wstring::npos;
    }
    CloseServiceHandle(svc);
  }
  CloseServiceHandle(scm);
  return ok && ServiceBinCurrent();
}

// 普通权限直接启动已装好的服务（不弹确认）。旧版本装的服务没开放给普通用户，会失败
bool StartInstalledService() {
  bool ok = false;
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return false;
  if (SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_START | SERVICE_QUERY_STATUS)) {
    ok = StartServiceW(svc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    CloseServiceHandle(svc);
  }
  CloseServiceHandle(scm);
  return ok;
}

// 管理员：把被控端拷到服务目录、装好 / 更新服务并启动
std::wstring InstallAndStartService(DWORD start_type) {
  StopHostService();  // 正在跑的那份要先停，才拷得进新文件
  if (!CopyToServiceBin()) return L"把被控端拷到 " + ServiceBinDir() + L" 失败";
  return StartHostService(ServiceBinDir(), L"", start_type);
}

// 开机后本程序在托盘里待命（自己用：开机就能点开连别人；被控状态也看得到）
void SetRunAtLogon(bool on) {
  HKEY k = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
  if (on) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring cmd = L"\"" + std::wstring(self) + L"\" --tray";
    RegSetValueExW(k, kRunName, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                   static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
  } else {
    RegDeleteValueW(k, kRunName);
  }
  RegCloseKey(k);
}

// 打开 / 关闭「开机自动启动」（必须是管理员）：开 = 服务开机自动运行（不用登录就能被连）+ 登录后本程序在托盘待命
bool SetAutoStart(bool on) {
  if (on) {
    const std::wstring err = InstallAndStartService(SERVICE_AUTO_START);
    if (!err.empty()) {
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"开机自动启动没打开", err);
      return false;
    }
    g_service_mode = true;
    SetRunAtLogon(true);
    IniSet(L"host", L"autostart", L"1");
    return true;
  }
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  bool ok = false;
  if (scm) {
    if (SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_CHANGE_CONFIG)) {
      ok = ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DEMAND_START, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr,
                                nullptr, nullptr, nullptr, nullptr) != FALSE;
      CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
  }
  if (ok) {
    SetRunAtLogon(false);
    IniSet(L"host", L"autostart", L"0");
  }
  return ok;
}

// 管理员界面启动时：开机自动启动用的还是旧版本 → 换成这个文件夹里的（会断开正在进行的连接）
void RefreshServiceBinIfOld() {
  if (!g_elevated || !AutoStartEnabled() || ServiceUsable()) return;
  SetAutoStart(true);
}

void OnAutoStartToggle() {
  const bool want = Checked(kAutoStart);
  if (!g_elevated) {
    SetChecked(kAutoStart, !want);  // 先恢复原样，提权后的新窗口再改
    IniSet(L"host", L"autostart_pending", want ? L"on" : L"off");
    if (RelaunchElevated()) {
      DestroyWindow(g_wnd);
    } else {
      IniSet(L"host", L"autostart_pending", L"");
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"开关没有改", L"要在 Windows 的确认窗口里点「是」。");
    }
    return;
  }
  if (want) {
    if (SetAutoStart(true))
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Ok, L"已开启开机自动启动", L"开机不用登录就能被连，登录后 BlinkDesk 在托盘待命。");
    else
      SetChecked(kAutoStart, false);
  } else {
    if (!SetAutoStart(false)) {
      SetChecked(kAutoStart, true);
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"没关掉", L"服务设置没改成，再试一次。");
    } else {
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Ok, L"已关闭开机自动启动", L"现在仍在被控，要停止请点「停止被控」。");
    }
  }
  UpdateHostStatus();
}

// 有没有 NVIDIA 显卡（被控端靠它的 NVENC 编码；没有就要 OpenH264）
bool HasNvidiaGpu() {
  IDXGIFactory1* f = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f)))) return false;
  bool nv = false;
  IDXGIAdapter1* a = nullptr;
  for (UINT i = 0; !nv && f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
    DXGI_ADAPTER_DESC1 d{};
    if (SUCCEEDED(a->GetDesc1(&d))) nv = d.VendorId == 0x10DE;
    a->Release();
  }
  f->Release();
  return nv;
}

// 开始被控后：没有 NVIDIA 显卡、又没放 OpenH264 时，被控端编不了码，对方只会看到提示。这里先告诉这台电脑前的人（每次运行只说一次）
void WarnIfNoEncoder() {
  static bool shown = false;
  if (shown || HasNvidiaGpu()) return;
  if (GetFileAttributesW((ExeDir() + L"\\" + kOpenH264Dll).c_str()) != INVALID_FILE_ATTRIBUTES) return;
  shown = true;
  rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"这台电脑出不了画面",
                 L"没有 NVIDIA 显卡时，要把 openh264-2.4.1-win64.dll 放进 BlinkDesk 文件夹（下载方法见使用说明），再重新开始被控。");
}

void OnStartStopHost() {
  if (g_service_mode && HostRunning()) {
    StopHostService();
    if (HostRunning()) {  // 旧版本装的服务没开放给普通用户：要管理员停一次
      if (!g_elevated && RelaunchElevated(false, true)) {
        DestroyWindow(g_wnd);
        return;
      }
      rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"没有停止", L"要在 Windows 的确认窗口里点「是」。");
      return;
    }
    g_service_mode = false;
    UpdateHostStatus();
    return;
  }
  if (HostRunning()) {
    g_host_stopping = true;  // 用户点的停止，不算「启动后马上退出」
    TerminateProcess(g_host_proc, 0);  // 子进程在 rc-host 的作业里一起结束
    WaitForSingleObject(g_host_proc, 3000);
    UpdateHostStatus();
    return;
  }
  const DWORD start_type = AutoStartEnabled() ? SERVICE_AUTO_START : SERVICE_DEMAND_START;
  if (g_elevated) {
    const std::wstring err = InstallAndStartService(start_type);
    if (err.empty()) {
      g_service_mode = true;
      UpdateHostStatus();
      WarnIfNoEncoder();
      return;
    }
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Warn, L"后台服务没装上", err + L"\n先用普通方式被控，虚拟机里可能点不了。");
  } else {
    if (ServiceUsable() && StartInstalledService()) {
      g_service_mode = true;
      UpdateHostStatus();
      WarnIfNoEncoder();
      return;
    }
    // 第一次用、或换了新版本：管理员装一次服务。Windows 会弹窗确认，点「是 / Yes」；以后就不用了
    if (RelaunchElevated(true)) {
      DestroyWindow(g_wnd);
      return;
    }
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"先用普通方式被控", L"对方暂时点不了虚拟机和任务管理器。下次开始被控时点「是」就好。");
  }
  if (Launch(L"rc-host.exe", L"", &g_host_proc)) {
    if (g_job) AssignProcessToJobObject(g_job, g_host_proc);
    g_host_started_ms = GetTickCount64();
  }
  UpdateHostStatus();
  if (g_host_proc) WarnIfNoEncoder();
}

void AddTray() {
  if (g_tray_added) return;
  g_tray.hWnd = g_wnd;
  g_tray.uID = 1;
  g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  g_tray.uCallbackMessage = kMsgTray;
  g_tray.hIcon = AppIcon(GetSystemMetrics(SM_CXSMICON));
  if (!g_tray.hIcon) g_tray.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wcscpy_s(g_tray.szTip, L"BlinkDesk");
  g_tray_added = Shell_NotifyIconW(NIM_ADD, &g_tray) != FALSE;
}

// ---- 界面风格 A「深色电竞」----
// 全部自绘：左侧导航 + 右侧内容；按钮、开关、最近连接卡片都是 BS_OWNERDRAW，用 GDI+ 画圆角和渐变（抗锯齿）
namespace col {
constexpr uint32_t kBg = 0x12151c, kNav = 0x0f1218, kLine = 0x1c2130, kText = 0xe6e9f0, kSub = 0x6c7489,
                   kNavText = 0x8b93a7, kCyan = 0x00e5ff, kCyanLt = 0x5ff0ff, kPurple = 0x7c4dff, kCard = 0x181c25,
                   kCardBorder = 0x222939, kInput = 0x1a1f29, kInputBorder = 0x262d3b, kDanger = 0xff5c7a,
                   kOk = 0x3ddc97, kBtnText = 0x0b0d12, kItemText = 0xc9d1e3, kIcoBg = 0x2b3345;
}
constexpr int kNavW = 170;  // 左侧导航宽（逻辑像素）
constexpr int kClientW = 680, kClientH = 470;
constexpr UINT_PTR kTimerCopied = 2;

HFONT g_font_h1, g_font_small, g_font_addr, g_font_icon, g_font_icon_s, g_font_bold;
HFONT g_font_mid;  // 15 号常规字（导航、输入框、最近连接），少用粗体，看起来更像正规软件
HBRUSH g_br_bg, g_br_input;
HWND g_hover = nullptr;  // 鼠标停在哪个自绘控件上
int g_combo_h = 28;

Gdiplus::Color Gc(uint32_t rgb, BYTE a = 255) {
  return Gdiplus::Color(a, (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
}
COLORREF Cr(uint32_t rgb) { return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }

void RoundPath(Gdiplus::GraphicsPath& p, float x, float y, float w, float h, float r) {
  const float d = r * 2;
  p.AddArc(x, y, d, d, 180, 90);
  p.AddArc(x + w - d, y, d, d, 270, 90);
  p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
  p.AddArc(x, y + h - d, d, d, 90, 90);
  p.CloseFigure();
}
void FillRound(Gdiplus::Graphics& g, const RECT& r, float rad, const Gdiplus::Brush& b) {
  Gdiplus::GraphicsPath p;
  RoundPath(p, (float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top), rad);
  g.FillPath(&b, &p);
}
void StrokeRound(Gdiplus::Graphics& g, const RECT& r, float rad, Gdiplus::Color c, float w = 1.0f) {
  Gdiplus::GraphicsPath p;
  RoundPath(p, r.left + w / 2, r.top + w / 2, (float)(r.right - r.left) - w, (float)(r.bottom - r.top) - w, rad);
  Gdiplus::Pen pen(c, w);
  g.DrawPath(&pen, &p);
}
void Fill(HDC dc, const RECT& r, uint32_t rgb) {
  HBRUSH b = CreateSolidBrush(Cr(rgb));
  FillRect(dc, &r, b);
  DeleteObject(b);
}
void Text(HDC dc, const std::wstring& s, RECT r, HFONT f, uint32_t rgb, UINT fmt) {
  SelectObject(dc, f);
  SetTextColor(dc, Cr(rgb));
  SetBkMode(dc, TRANSPARENT);
  DrawTextW(dc, s.c_str(), -1, &r, fmt | DT_NOPREFIX);
}
RECT Rc(int x, int y, int w, int h) { return {S(x), S(y), S(x + w), S(y + h)}; }

// 双缓冲：先画到内存位图，析构时一次贴上去（不闪）
struct Buffer {
  HDC target, dc;
  HBITMAP bmp, old;
  RECT r;
  Buffer(HDC t, const RECT& rc) : target(t), r(rc) {
    dc = CreateCompatibleDC(t);
    bmp = CreateCompatibleBitmap(t, r.right - r.left, r.bottom - r.top);
    old = (HBITMAP)SelectObject(dc, bmp);
    SetViewportOrgEx(dc, -r.left, -r.top, nullptr);
  }
  ~Buffer() {
    SetViewportOrgEx(dc, 0, 0, nullptr);
    BitBlt(target, r.left, r.top, r.right - r.left, r.bottom - r.top, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
  }
};

void InitGraphics(Gdiplus::Graphics& g) {
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
}

// 渐变主按钮（青 → 紫）
void DrawGradient(Gdiplus::Graphics& g, const RECT& r, float rad, BYTE alpha = 255) {
  Gdiplus::LinearGradientBrush br(Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top),
                                  Gc(col::kCyan, alpha), Gc(col::kPurple, alpha), 20.0f);
  FillRound(g, r, rad, br);
}

bool IsToggle(int id) {
  return id == kRememberPw || id == kAutoStart;
}
bool IsGhost(int id) { return id == kCopyAddr || id == kRefreshPw || id == kHistDelete || id == kPwRandom || id == kKeysReset; }
bool IsKeyBtn(int id) { return id >= kKeyBtn0 && id < kKeyBtn0 + rc::hotkeys::kCount; }
bool IsNavTab(int id) { return id == kTabClient || id == kTabHost || id == kTabKeys; }
int NavPage(int id) { return id == kTabHost ? kPageHost : id == kTabKeys ? kPageKeys : kPageClient; }
int g_recording = -1;  // 快捷键页：正在录第几行（-1 = 没在录）
bool IsRecent(int id) { return id >= kRecent0 && id < kRecent0 + 4; }
// 最近连接卡片对应的电脑已经探测到不在线（还没探测出结果时算可连）
bool RecentOffline(int id) {
  const size_t i = static_cast<size_t>(id - kRecent0);
  if (i >= g_recent.size()) return false;
  auto it = g_online.find(g_recent[i]);
  return it != g_online.end() && !it->second;
}

void DrawItem(const DRAWITEMSTRUCT* d) {
  const int id = static_cast<int>(d->CtlID);
  const RECT rc = d->rcItem;
  const bool hover = d->hwndItem == g_hover, pressed = (d->itemState & ODS_SELECTED) != 0,
             disabled = (d->itemState & ODS_DISABLED) != 0;
  wchar_t buf[256];
  GetWindowTextW(d->hwndItem, buf, 256);
  const std::wstring text = buf;
  Buffer b(d->hDC, rc);
  HDC dc = b.dc;
  const bool on_nav = IsNavTab(id) || id == kOpenLogs;
  Fill(dc, rc, on_nav ? col::kNav : col::kBg);
  const int w = rc.right - rc.left, h = rc.bottom - rc.top;
  {
    Gdiplus::Graphics g(dc);
    InitGraphics(g);
    if (IsNavTab(id)) {
      const bool sel = NavPage(id) == g_page;
      if (sel) {
        Gdiplus::LinearGradientBrush br(Gdiplus::Rect(0, 0, w, h), Gc(col::kCyan, 41), Gc(col::kCyan, 0), 0.0f);
        g.FillRectangle(&br, 0, 0, w, h);
        Gdiplus::SolidBrush bar(Gc(col::kCyan));
        g.FillRectangle(&bar, 0, 0, S(3), h);
      } else if (hover) {
        Gdiplus::SolidBrush br(Gc(0x161a22));
        g.FillRectangle(&br, 0, 0, w, h);
      }
    } else if (id == kConnect || id == kStartHost || id == kHistConnect || id == kPwSave) {
      RECT r = rc;
      const bool stop = id == kStartHost && g_status_on;
      if (stop) {
        Gdiplus::SolidBrush br(Gc(col::kDanger, hover ? 40 : 22));
        FillRound(g, r, (float)S(8), br);
        StrokeRound(g, r, (float)S(8), Gc(col::kDanger, 200), (float)S(1));
      } else {
        DrawGradient(g, r, (float)S(8), disabled ? 90 : 255);
        if (hover || pressed) {
          Gdiplus::SolidBrush ov(pressed ? Gdiplus::Color(50, 0, 0, 0) : Gdiplus::Color(30, 255, 255, 255));
          FillRound(g, r, (float)S(8), ov);
        }
      }
    } else if (IsKeyBtn(id)) {  // 快捷键：像输入框，正在录的那行青色描边
      const bool rec = g_recording == id - kKeyBtn0;
      Gdiplus::SolidBrush br(Gc(rec ? 0x13252c : col::kInput));
      FillRound(g, rc, (float)S(6), br);
      StrokeRound(g, rc, (float)S(6), rec || hover ? Gc(col::kCyan, rec ? 230 : 140) : Gc(col::kInputBorder), (float)S(1));
    } else if (IsGhost(id)) {
      Gdiplus::SolidBrush br(Gc(col::kInput));
      FillRound(g, rc, (float)S(6), br);
      StrokeRound(g, rc, (float)S(6), hover ? Gc(col::kCyan, 160) : Gc(col::kIcoBg), (float)S(1));
    } else if (IsToggle(id)) {
      const bool on = Checked(id);
      const int tw = S(38), th = S(20), ty = (h - th) / 2;
      RECT pill{0, ty, tw, ty + th};
      if (on) {
        DrawGradient(g, pill, th / 2.0f, disabled ? 90 : 255);
      } else {
        Gdiplus::SolidBrush br(Gc(0x2a3142, disabled ? 120 : 255));
        FillRound(g, pill, th / 2.0f, br);
        if (hover && !disabled) StrokeRound(g, pill, th / 2.0f, Gc(col::kCyan, 140), (float)S(1));
      }
      const int k = S(14), kx = on ? tw - k - S(3) : S(3);
      Gdiplus::SolidBrush knob(on ? Gc(col::kBtnText) : Gc(disabled ? 0x3a4152 : 0x8b93a7));
      g.FillEllipse(&knob, kx, ty + (th - k) / 2, k, k);
    } else if (IsRecent(id)) {
      const bool live = hover && !RecentOffline(id);  // 不在线的卡片悬停也不亮、不给「连接」
      Gdiplus::SolidBrush br(Gc(col::kCard, RecentOffline(id) ? 150 : 255));
      FillRound(g, rc, (float)S(8), br);
      StrokeRound(g, rc, (float)S(8), live ? Gc(col::kCyan, 150) : Gc(col::kCardBorder), (float)S(1));
      const int is = S(24);
      RECT ico{S(10), (h - is) / 2, S(10) + is, (h - is) / 2 + is};
      Gdiplus::SolidBrush ib(Gc(col::kIcoBg));
      FillRound(g, ico, (float)S(6), ib);
      StrokeRound(g, ico, (float)S(6), RecentOffline(id) ? Gc(col::kSub) : Gc(col::kCyan), (float)S(2));
    }
  }
  // 文字（GDI，ClearType）
  if (IsNavTab(id)) {
    const bool sel = NavPage(id) == g_page;
    const uint32_t c = sel ? col::kCyanLt : hover ? col::kText : col::kNavText;
    Text(dc, id == kTabClient ? L"\xE8A7" : id == kTabHost ? L"\xE770" : L"\xE765", {S(18), 0, S(44), h}, g_font_icon, c,
         DT_SINGLELINE | DT_VCENTER);
    Text(dc, text, {S(46), 0, w, h}, sel ? g_font_big : g_font_mid, c, DT_SINGLELINE | DT_VCENTER);
  } else if (id == kOpenLogs) {
    const uint32_t c = hover ? col::kCyanLt : col::kSub;
    Text(dc, L"\xE838", {S(18), 0, S(40), h}, g_font_icon_s, c, DT_SINGLELINE | DT_VCENTER);
    Text(dc, text, {S(40), 0, w, h}, g_font_small, c, DT_SINGLELINE | DT_VCENTER);
  } else if (id == kAllHistory) {
    Text(dc, text, {0, 0, w, h}, g_font_small, hover ? col::kCyanLt : col::kCyan, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
  } else if (id == kConnect || id == kStartHost || id == kHistConnect || id == kPwSave) {
    const bool stop = id == kStartHost && g_status_on;
    Text(dc, text, {0, 0, w, h}, g_font_bold, stop ? col::kDanger : col::kBtnText, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
  } else if (IsKeyBtn(id)) {
    const bool rec = g_recording == id - kKeyBtn0;
    Text(dc, text, {S(8), 0, w - S(8), h}, rec ? g_font_small : g_font, rec ? col::kCyanLt : col::kText,
         DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
  } else if (IsGhost(id)) {
    const uint32_t c = hover ? col::kCyanLt : col::kItemText;
    Text(dc, id == kCopyAddr ? L"\xE8C8" : id == kHistDelete ? L"\xE74D" : id == kRefreshPw ? L"\xE70F" : L"\xE72C", {S(10), 0, S(28), h}, g_font_icon_s, c, DT_SINGLELINE | DT_VCENTER);
    Text(dc, text, {S(30), 0, w - S(6), h}, g_font_small, c, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
  } else if (IsToggle(id)) {
    Text(dc, text, {S(50), 0, w, h}, g_font, disabled ? 0x4a5163 : col::kItemText, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
  } else if (IsRecent(id)) {
    const int is = S(24);
    const bool offline = RecentOffline(id), live = hover && !offline;
    Text(dc, L"\xE7F4", {S(10), 0, S(10) + is, h}, g_font_icon_s, offline ? col::kSub : col::kCyan,
         DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    // 对方电脑名（连上过才知道，不知道就显示设备码）+ 在线状态；在线的鼠标放上去显示「连接 ›」，不在线的不变
    const size_t idx = static_cast<size_t>(id - kRecent0);
    const std::wstring entry = idx < g_recent.size() ? g_recent[idx] : L"";
    const std::wstring name = entry.empty() ? L"" : IniGet(L"names", entry.c_str(), L"");
    auto on = g_online.find(entry);
    const bool online = on != g_online.end() && on->second;
    const std::wstring right = live ? L"连接 ›" : OnlineText(entry);
    Text(dc, name.empty() ? text : name, {S(44), 0, w - S(78), h}, g_font_mid, offline ? col::kNavText : col::kText,
         DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    Text(dc, right, {w - S(78), 0, w - S(10), h}, g_font_small, live ? col::kCyanLt : online ? col::kOk : col::kSub,
         DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
  }
}

// 本机地址卡片里的大字：带一圈青色辉光（GDI+ 多次偏移叠加）
void DrawGlowText(HDC dc, const std::wstring& s, int x, int y) {
  Gdiplus::Graphics g(dc);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
  Gdiplus::Font f(dc, g_font_addr);
  if (f.GetLastStatus() != Gdiplus::Ok) {
    Text(dc, s, {x, y, x + S(400), y + S(44)}, g_font_addr, col::kText, DT_SINGLELINE);
    return;
  }
  Gdiplus::SolidBrush glow(Gc(col::kCyan, 9));
  for (int dy = -3; dy <= 3; ++dy)
    for (int dx = -3; dx <= 3; ++dx)
      if (dx * dx + dy * dy <= 10) g.DrawString(s.c_str(), -1, &f, Gdiplus::PointF((float)(x + dx), (float)(y + dy)), &glow);
  Gdiplus::SolidBrush white(Gc(0xffffff));
  g.DrawString(s.c_str(), -1, &f, Gdiplus::PointF((float)x, (float)y), &white);
}

void Paint(HDC target, const RECT& client) {
  Buffer b(target, client);
  HDC dc = b.dc;
  Fill(dc, client, col::kBg);
  RECT nav{0, 0, S(kNavW), client.bottom};
  Fill(dc, nav, col::kNav);
  Fill(dc, {S(kNavW), 0, S(kNavW) + 1, client.bottom}, col::kLine);
  {
    Gdiplus::Graphics g(dc);
    InitGraphics(g);
    if (g_page == kPageClient) {
      Gdiplus::SolidBrush ib(Gc(col::kInput));  // 连接密码输入框的外框
      FillRound(g, Rc(200, 180, 180, 30), (float)S(6), ib);
      StrokeRound(g, Rc(200, 180, 180, 30), (float)S(6), Gc(col::kInputBorder), (float)S(1));
    }
    if (g_host_page) {
      // 设备码卡片
      const RECT card = Rc(200, 92, 450, 96);
      Gdiplus::LinearGradientBrush br(Gdiplus::Rect(card.left, card.top, card.right - card.left, card.bottom - card.top),
                                      Gc(0x17202c), Gc(0x141821), 90.0f);
      FillRound(g, card, (float)S(10), br);
      StrokeRound(g, card, (float)S(10), Gc(col::kCyan, 80), (float)S(1));
      Gdiplus::Pen sep(Gc(col::kCyan, 40), (float)S(1));  // 设备码和密码之间的竖线
      g.DrawLine(&sep, S(458), S(106), S(458), S(174));
    }
  }
  // 左上角换成 BlinkDesk 图标（app\blinkdesk.ico，按当前 DPI 取正好的尺寸，不缩放发糊）
  if (HICON brand = AppIcon(S(32))) DrawIconEx(dc, S(17), S(21), brand, S(32), S(32), 0, nullptr, DI_NORMAL);
  Text(dc, L"BlinkDesk", Rc(58, 20, 110, 20), g_font_big, col::kText, DT_SINGLELINE);
  Text(dc, std::format(L"版本 {}", rc::kVersionText), Rc(58, 40, 110, 16), g_font_small, col::kSub, DT_SINGLELINE);

  const UINT one = DT_SINGLELINE;
  if (g_page == kPageKeys) {
    Text(dc, L"快捷键", Rc(200, 24, 450, 30), g_font_h1, col::kText, one);
    Text(dc, L"点右边的按键框，再按新的组合键。", Rc(200, 58, 450, 18), g_font_small, col::kSub, one | DT_END_ELLIPSIS);
    for (int i = 0; i < rc::hotkeys::kCount; ++i)
      Text(dc, rc::hotkeys::Label(static_cast<rc::hotkeys::Action>(i)), Rc(200, 100 + i * 38, 225, 30), g_font, col::kItemText,
           one | DT_VCENTER | DT_END_ELLIPSIS);
  } else if (!g_host_page) {
    Text(dc, L"连接别的电脑", Rc(200, 24, 450, 30), g_font_h1, col::kText, one);
    Text(dc, L"对方设备码", Rc(200, 94, 300, 18), g_font_small, col::kSub, one);
    Text(dc, L"连接密码", Rc(200, 160, 200, 18), g_font_small, col::kSub, one);
    Text(dc, L"最近连接", Rc(200, 240, 200, 18), g_font_small, col::kSub, one);
    if (g_recent.empty())
      Text(dc, L"还没有连接记录", Rc(200, 266, 450, 20), g_font, 0x4a5163, one);
  } else {
    Text(dc, L"让别人控制我", Rc(200, 24, 450, 30), g_font_h1, col::kText, one);
    Text(dc, L"本机设备码", Rc(218, 102, 230, 18), g_font_small, col::kSub, one);
    DrawGlowText(dc, auth::FormatId(g_creds.id), S(216), S(126));
    Text(dc, L"连接密码", Rc(476, 102, 160, 18), g_font_small, col::kSub, one);
    Text(dc, g_creds.password, Rc(476, 118, 160, 32), g_font_h1, col::kCyanLt, one | DT_VCENTER);
    if (!g_creds_saved) {
      Text(dc, L"设备码没保存成功，请以管理员身份运行一次。", Rc(200, 194, 450, 18), g_font_small, col::kDanger,
           one | DT_END_ELLIPSIS);
    } else if (!g_addrs.empty()) {  // 灰字只留地址（设备码找不到时对方可以填地址）
      std::wstring line = L"地址：";
      for (size_t i = 0; i < g_addrs.size() && i < 3; ++i) line += (i ? L"  " : L"") + g_addrs[i].ip;
      Text(dc, line, Rc(200, 194, 450, 18), g_font_small, col::kSub, one | DT_END_ELLIPSIS);
    }
    Text(dc, g_status_text, Rc(396, 280, 254, 42), g_font_big, g_status_on ? col::kOk : col::kSub,
         one | DT_VCENTER | DT_END_ELLIPSIS);
  }
}

// 自绘控件的悬停效果 + 手形光标
LRESULT CALLBACK HoverProc(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
  switch (m) {
    case WM_MOUSEMOVE:
      if (g_hover != h) {
        if (g_hover) InvalidateRect(g_hover, nullptr, FALSE);
        g_hover = h;
        InvalidateRect(h, nullptr, FALSE);
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
      }
      break;
    case WM_MOUSELEAVE:
      if (g_hover == h) {
        g_hover = nullptr;
        InvalidateRect(h, nullptr, FALSE);
      }
      break;
    case WM_SETCURSOR:
      if (IsWindowEnabled(h)) {
        const int cid = GetDlgCtrlID(h);
        SetCursor(LoadCursorW(nullptr, IsRecent(cid) && RecentOffline(cid) ? IDC_ARROW : IDC_HAND));
        return TRUE;
      }
      break;
    case WM_LBUTTONDBLCLK:  // 自绘按钮双击默认不算点击；开关连点两下要能切两次
      m = WM_LBUTTONDOWN;
      break;
  }
  return DefSubclassProc(h, m, wp, lp);
}

// 深色模式：标题栏、下拉框、滚动条、右键菜单（uxtheme 未公开的序号函数，取不到就跳过）
using SetPreferredAppModeFn = int(WINAPI*)(int);
using AllowDarkModeForWindowFn = bool(WINAPI*)(HWND, bool);
AllowDarkModeForWindowFn g_allow_dark = nullptr;
void InitDarkMode() {
  HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!ux) return;
  if (auto set = reinterpret_cast<SetPreferredAppModeFn>(GetProcAddress(ux, MAKEINTRESOURCEA(135)))) set(2);  // ForceDark
  g_allow_dark = reinterpret_cast<AllowDarkModeForWindowFn>(GetProcAddress(ux, MAKEINTRESOURCEA(133)));
  if (auto flush = reinterpret_cast<void(WINAPI*)()>(GetProcAddress(ux, MAKEINTRESOURCEA(136)))) flush();
}
void DarkControl(HWND c, const wchar_t* theme) {
  if (g_allow_dark) g_allow_dark(c, true);
  SetWindowTheme(c, theme, nullptr);
}

HWND Ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id,
         std::vector<HWND>* group, HFONT font = nullptr) {
  HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_wnd,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
  SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : g_font), TRUE);
  if (group) group->push_back(c);
  if ((style & BS_TYPEMASK) == BS_OWNERDRAW && wcscmp(cls, L"BUTTON") == 0) SetWindowSubclass(c, HoverProc, 1, 0);
  return c;
}

HFONT MakeFont(int px, int weight, const wchar_t* face = L"Microsoft YaHei UI") {
  return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}

// 最近连接卡片：最多 4 个，只在控制页显示
void UpdateRecentCards() {
  for (int i = 0; i < 4; ++i) {
    HWND c = Item(kRecent0 + i);
    if (!c) continue;
    const bool has = i < static_cast<int>(g_recent.size());
    if (has) SetWindowTextW(c, Display(g_recent[i]).c_str());
    ShowWindow(c, has && g_page == kPageClient ? SW_SHOW : SW_HIDE);
    InvalidateRect(c, nullptr, FALSE);
  }
}

// 连一条记录：填进地址框和记住的密码；没记住密码就让用户先填
void ConnectEntry(const std::wstring& entry) {
  ShowPage(kPageClient);
  SetWindowTextW(Item(kHostCombo), Display(entry).c_str());
  FillRememberedPassword(entry, true);
  if (GetText(Item(kPassword)).empty()) {
    SetForegroundWindow(g_wnd);
    SetFocus(Item(kPassword));
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"还没填密码", L"这台电脑没记住密码，填上后再连接。");
    return;
  }
  OnConnect();
}

void DeleteEntry(const std::wstring& entry) {
  auto v = HistoryList();
  v.erase(std::remove(v.begin(), v.end(), entry), v.end());
  SaveHistoryList(v);
  for (const wchar_t* sec : {L"names", L"addr", L"lasttime", L"passwords"}) IniDel(sec, entry.c_str());
  g_online.erase(entry);
  if (IniGet(L"client", L"last", L"") == entry) IniSet(L"client", L"last", L"");
  FillHistory(GetText(Item(kHostCombo)));
  RefreshHistoryWindow();
}

// ---- 连接记录窗口 ----
std::vector<std::wstring> g_hist_rows;  // 列表每一行对应的记录

void RefreshHistoryWindow() {
  if (!g_hist_wnd) return;
  HWND lv = GetDlgItem(g_hist_wnd, kHistList);
  const int sel = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
  const std::wstring sel_entry = sel >= 0 && sel < static_cast<int>(g_hist_rows.size()) ? g_hist_rows[sel] : L"";
  ListView_DeleteAllItems(lv);
  g_hist_rows = HistoryList();
  for (int i = 0; i < static_cast<int>(g_hist_rows.size()); ++i) {
    const std::wstring& e = g_hist_rows[i];
    std::wstring name = IniGet(L"names", e.c_str(), L"");
    if (name.empty()) name = L"未知";
    const std::wstring code = Display(e), when = IniGet(L"lasttime", e.c_str(), L"—"), st = OnlineText(e);
    LVITEMW it{};
    it.mask = LVIF_TEXT;
    it.iItem = i;
    it.pszText = const_cast<wchar_t*>(name.c_str());
    ListView_InsertItem(lv, &it);
    ListView_SetItemText(lv, i, 1, const_cast<wchar_t*>(code.c_str()));
    ListView_SetItemText(lv, i, 2, const_cast<wchar_t*>(when.c_str()));
    ListView_SetItemText(lv, i, 3, const_cast<wchar_t*>(st.c_str()));
    if (e == sel_entry) ListView_SetItemState(lv, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
  }
  EnableWindow(GetDlgItem(g_hist_wnd, kHistConnect), !g_hist_rows.empty());
  EnableWindow(GetDlgItem(g_hist_wnd, kHistDelete), !g_hist_rows.empty());
}

std::wstring SelectedHistory() {
  HWND lv = GetDlgItem(g_hist_wnd, kHistList);
  const int sel = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
  return sel >= 0 && sel < static_cast<int>(g_hist_rows.size()) ? g_hist_rows[sel] : L"";
}

// 列表的表头是列表自己的子窗口，它的自绘通知发给列表：子类化列表，把表头文字改成浅色
LRESULT CALLBACK HistListProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
  if (msg == WM_NOTIFY) {
    auto* nm = reinterpret_cast<NMHDR*>(lp);
    if (nm->hwndFrom == ListView_GetHeader(h) && nm->code == NM_CUSTOMDRAW) {
      auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lp);
      if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
      if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
        SetTextColor(cd->hdc, Cr(col::kSub));
        return CDRF_DODEFAULT;
      }
    }
  }
  return DefSubclassProc(h, msg, wp, lp);
}

LRESULT CALLBACK HistProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int hh, int id) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(hh), h,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
        if ((style & BS_TYPEMASK) == BS_OWNERDRAW) SetWindowSubclass(c, HoverProc, 1, 0);
        return c;
      };
      HWND lv = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP, 16, 16, 588, 300, kHistList);
      ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
      SetWindowSubclass(lv, HistListProc, 1, 0);
      SetWindowTheme(lv, L"DarkMode_Explorer", nullptr);
      if (HWND hdr = ListView_GetHeader(lv)) SetWindowTheme(hdr, L"DarkMode_ItemsView", nullptr);
      ListView_SetBkColor(lv, Cr(col::kCard));
      ListView_SetTextBkColor(lv, Cr(col::kCard));
      ListView_SetTextColor(lv, Cr(col::kText));
      const struct { const wchar_t* t; int w; } cols[] = {{L"电脑名", 170}, {L"设备码 / 地址", 140}, {L"上次连接", 150}, {L"状态", 100}};
      for (int i = 0; i < 4; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.pszText = const_cast<wchar_t*>(cols[i].t);
        c.cx = S(cols[i].w);
        ListView_InsertColumn(lv, i, &c);
      }
      mk(L"BUTTON", L"连接", BS_OWNERDRAW | WS_TABSTOP, 484, 330, 120, 36, kHistConnect);
      mk(L"BUTTON", L"删除这条", BS_OWNERDRAW | WS_TABSTOP, 364, 334, 108, 28, kHistDelete);
      g_hist_wnd = h;
      RefreshHistoryWindow();
      StartProbe();
      SetTimer(h, 1, 5000, nullptr);
      return 0;
    }
    case WM_TIMER:
      StartProbe();
      return 0;
    case WM_COMMAND:
      if (LOWORD(wp) == kHistConnect || LOWORD(wp) == kHistDelete) {
        const std::wstring e = SelectedHistory();
        if (e.empty()) {
          rc::ui::Dialog(h, rc::ui::Tone::Info, L"先选一台电脑", L"在列表里点一下要操作的那台。");
        } else if (LOWORD(wp) == kHistConnect) {
          DestroyWindow(h);
          ConnectEntry(e);
        } else {
          std::wstring name = IniGet(L"names", e.c_str(), L"");
          if (rc::ui::Dialog(h, rc::ui::Tone::Ask, L"删除这条记录？",
                             std::format(L"「{}」和记住的密码会一起删掉。", name.empty() ? Display(e) : name), L"删除",
                             L"取消"))
            DeleteEntry(e);
        }
      }
      return 0;
    case WM_NOTIFY: {
      auto* nm = reinterpret_cast<NMHDR*>(lp);
      if (nm->idFrom == kHistList && nm->code == NM_CUSTOMDRAW) {  // 「在线」那一格用绿色
        auto* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(lp);
        if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYSUBITEMDRAW;
        if (cd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
          const size_t row = static_cast<size_t>(cd->nmcd.dwItemSpec);
          const bool online = cd->iSubItem == 3 && row < g_hist_rows.size() && g_online.count(g_hist_rows[row]) &&
                              g_online[g_hist_rows[row]] == 1;
          cd->clrText = Cr(online ? col::kOk : col::kText);
          return CDRF_DODEFAULT;
        }
        return CDRF_DODEFAULT;
      }
      if (nm->idFrom == kHistList && nm->code == NM_DBLCLK) {
        const std::wstring e = SelectedHistory();
        if (!e.empty()) {
          DestroyWindow(h);
          ConnectEntry(e);
        }
      } else if (nm->idFrom == kHistList && nm->code == LVN_KEYDOWN &&
                 reinterpret_cast<NMLVKEYDOWN*>(lp)->wVKey == VK_DELETE) {
        PostMessageW(h, WM_COMMAND, kHistDelete, 0);
      }
      return 0;
    }
    case WM_DRAWITEM:
      DrawItem(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
      return TRUE;
    case WM_ERASEBKGND: {
      RECT r;
      GetClientRect(h, &r);
      Fill(reinterpret_cast<HDC>(wp), r, col::kBg);
      return 1;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      Text(dc, L"双击一行就连接 · 在线 = 对方开着被控", Rc(16, 340, 340, 18), g_font_small, col::kSub,
           DT_SINGLELINE | DT_END_ELLIPSIS);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_DESTROY:
      g_hist_wnd = nullptr;
      g_hist_rows.clear();
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

void ShowHistoryWindow() {
  if (g_hist_wnd) {
    SetForegroundWindow(g_hist_wnd);
    return;
  }
  static bool reg = false;
  if (!reg) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = HistProc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_br_bg;
    wc.lpszClassName = L"RemoteControlHistory";
    RegisterClassExW(&wc);
    reg = true;
  }
  constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
  RECT r{0, 0, S(620), S(380)};
  AdjustWindowRectExForDpi(&r, kStyle, FALSE, 0, g_dpi);
  RECT mr;
  GetWindowRect(g_wnd, &mr);
  HWND w = CreateWindowExW(0, L"RemoteControlHistory", L"连接记录", kStyle, mr.left + S(30), mr.top + S(30), r.right - r.left,
                           r.bottom - r.top, g_wnd, nullptr, g_inst, nullptr);
  BOOL dark = TRUE;
  if (FAILED(DwmSetWindowAttribute(w, 20, &dark, sizeof(dark)))) DwmSetWindowAttribute(w, 19, &dark, sizeof(dark));
  ShowWindow(w, SW_SHOW);
}

// ---- 修改连接密码----
// 连接密码固定不变（不是每次启动都换），可以自己改。密码存 %ProgramData%\RemoteControl\host.ini，
// 被控端每次校验都重读，改完马上生效（已经连着的人不受影响）
HWND g_pw_wnd = nullptr;

bool ValidPassword(const std::wstring& pw, std::wstring* why) {
  if (pw.size() < 6 || pw.size() > 32) {
    *why = L"密码要 6～32 位。";
    return false;
  }
  bool digit = false, letter = false;
  for (wchar_t c : pw) {
    if (c >= L'0' && c <= L'9') digit = true;
    else if (c >= L'a' && c <= L'z') letter = true;
    else {
      *why = L"密码只能用英文字母和数字。";
      return false;
    }
  }
  if (!digit || !letter) {  // 至少 6 位，字母和数字都要有
    *why = L"密码里要同时有字母和数字，比如 abc123。";
    return false;
  }
  return true;
}

LRESULT CALLBACK PwProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int hh, int id) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(hh), h,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(id == kPwEdit ? g_font_big : g_font), TRUE);
        if ((style & BS_TYPEMASK) == BS_OWNERDRAW) SetWindowSubclass(c, HoverProc, 1, 0);
        return c;
      };
      HWND ed = mk(L"EDIT", g_creds.password.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, 26, 58, 240, 24, kPwEdit);
      SendMessageW(ed, EM_SETLIMITTEXT, 40, 0);
      mk(L"BUTTON", L"随机一个", BS_OWNERDRAW | WS_TABSTOP, 286, 54, 104, 30, kPwRandom);
      mk(L"BUTTON", L"保存", BS_OWNERDRAW | WS_TABSTOP | BS_DEFPUSHBUTTON, 270, 126, 120, 36, kPwSave);
      SetFocus(ed);
      SendMessageW(ed, EM_SETSEL, 0, -1);
      return 0;
    }
    case WM_COMMAND:
      if (LOWORD(wp) == kPwRandom) {
        SetWindowTextW(GetDlgItem(h, kPwEdit), auth::NewPassword().c_str());
      } else if (LOWORD(wp) == kPwSave || LOWORD(wp) == IDOK) {
        const std::wstring pw = auth::NormalizePassword(GetText(GetDlgItem(h, kPwEdit)));
        std::wstring why;
        if (!ValidPassword(pw, &why)) {
          rc::ui::Dialog(h, rc::ui::Tone::Info, L"密码不符合要求", why);
          return 0;
        }
        auth::DeviceCreds c = g_creds;
        c.password = pw;
        if (!auth::SaveCreds(c)) {
          rc::ui::Dialog(h, rc::ui::Tone::Warn, L"密码没保存", L"没有写入权限，请以管理员身份运行后再试。");
          return 0;
        }
        g_creds = c;  // 已经连着的人不受影响；之后的新连接用新密码
        IniSet(L"host", L"custom_password", L"1");
        InvalidateRect(g_wnd, nullptr, FALSE);
        DestroyWindow(h);
      } else if (LOWORD(wp) == IDCANCEL) {
        DestroyWindow(h);
      }
      return 0;
    case WM_DRAWITEM:
      DrawItem(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
      return TRUE;
    case WM_CTLCOLOREDIT: {
      HDC dc = reinterpret_cast<HDC>(wp);
      SetTextColor(dc, Cr(col::kText));
      SetBkColor(dc, Cr(col::kInput));
      return reinterpret_cast<LRESULT>(g_br_input);
    }
    case WM_ERASEBKGND: {
      RECT r;
      GetClientRect(h, &r);
      Fill(reinterpret_cast<HDC>(wp), r, col::kBg);
      return 1;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      {
        Gdiplus::Graphics g(dc);
        InitGraphics(g);
        Gdiplus::SolidBrush ib(Gc(col::kInput));
        FillRound(g, Rc(16, 52, 260, 36), (float)S(6), ib);
        StrokeRound(g, Rc(16, 52, 260, 36), (float)S(6), Gc(col::kCyan, 120), (float)S(1));
      }
      Text(dc, L"新的连接密码", Rc(16, 20, 300, 22), g_font_big, col::kText, DT_SINGLELINE);
      Text(dc, L"自己填：至少 6 位，英文字母和数字都要有，不分大小写；\n或者点「随机一个」。改了以后不会再自己变。", Rc(16, 96, 380, 36),
           g_font_small, col::kSub, 0);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_CLOSE:
      DestroyWindow(h);
      return 0;
    case WM_DESTROY:
      EnableWindow(g_wnd, TRUE);
      SetForegroundWindow(g_wnd);
      g_pw_wnd = nullptr;
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

void ShowPasswordDialog() {
  if (g_pw_wnd) {
    SetForegroundWindow(g_pw_wnd);
    return;
  }
  static bool reg = false;
  if (!reg) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = PwProc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_br_bg;
    wc.lpszClassName = L"RemoteControlPassword";
    RegisterClassExW(&wc);
    reg = true;
  }
  constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
  RECT r{0, 0, S(406), S(178)};
  AdjustWindowRectExForDpi(&r, kStyle, FALSE, 0, g_dpi);
  RECT mr;
  GetWindowRect(g_wnd, &mr);
  g_pw_wnd = CreateWindowExW(WS_EX_DLGMODALFRAME, L"RemoteControlPassword", L"修改连接密码", kStyle,
                             mr.left + S(160), mr.top + S(120), r.right - r.left, r.bottom - r.top, g_wnd, nullptr, g_inst,
                             nullptr);
  BOOL dark = TRUE;
  if (FAILED(DwmSetWindowAttribute(g_pw_wnd, 20, &dark, sizeof(dark)))) DwmSetWindowAttribute(g_pw_wnd, 19, &dark, sizeof(dark));
  EnableWindow(g_wnd, FALSE);  // 像对话框一样：先改完或取消
  ShowWindow(g_pw_wnd, SW_SHOW);
}

// ---- 快捷键页----
// 快捷键页：列出全部快捷键，可以自己改。点某一行的按键框 → 装一个临时的低级键盘钩子，
// 录下一次「修饰键 + 普通键」（这一下不交给别的程序），Esc 取消。存进 settings.ini [hotkeys]，控制端连接时读
HHOOK g_rec_hook = nullptr;
bool g_rec_win = false;  // 录的时候 Win 键自己记（Win 的按下 / 松开都吞掉，免得弹开始菜单）

void RefreshKeyButtons() {
  const auto keys = rc::hotkeys::Load();
  for (int i = 0; i < rc::hotkeys::kCount; ++i) {
    const auto a = static_cast<rc::hotkeys::Action>(i);
    SetWindowTextW(Item(kKeyBtn0 + i), g_recording == i ? L"请按新的组合键，Esc 取消" : rc::hotkeys::Format(a, keys[i]).c_str());
    InvalidateRect(Item(kKeyBtn0 + i), nullptr, FALSE);
  }
}

void StopRecording() {
  if (g_rec_hook) UnhookWindowsHookEx(g_rec_hook);
  g_rec_hook = nullptr;
  g_recording = -1;
  g_rec_win = false;
  RefreshKeyButtons();
}

LRESULT CALLBACK RecordHook(int code, WPARAM wp, LPARAM lp) {
  if (code != HC_ACTION || g_recording < 0) return CallNextHookEx(g_rec_hook, code, wp, lp);
  const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
  const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
  switch (k->vkCode) {
    case VK_LWIN: case VK_RWIN:
      g_rec_win = down;
      return 1;
    case VK_LCONTROL: case VK_RCONTROL: case VK_CONTROL:
    case VK_LMENU: case VK_RMENU: case VK_MENU:
    case VK_LSHIFT: case VK_RSHIFT: case VK_SHIFT:
      return CallNextHookEx(g_rec_hook, code, wp, lp);
    default: break;
  }
  if (!down) return 1;
  if (k->vkCode == VK_ESCAPE) {
    PostMessageW(g_wnd, kMsgKeyRecorded, 0, 0);
    return 1;
  }
  unsigned mods = 0;
  if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= rc::hotkeys::kCtrl;
  if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= rc::hotkeys::kAlt;
  if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= rc::hotkeys::kShift;
  if (g_rec_win) mods |= rc::hotkeys::kWin;
  PostMessageW(g_wnd, kMsgKeyRecorded, k->vkCode, mods | 0x100);
  return 1;
}

void StartRecording(int i) {
  if (g_recording == i) {  // 再点一次同一行 = 取消
    StopRecording();
    return;
  }
  if (!g_rec_hook) g_rec_hook = SetWindowsHookExW(WH_KEYBOARD_LL, RecordHook, g_inst, 0);
  g_recording = i;
  RefreshKeyButtons();
}

void OnKeyRecorded(unsigned vk, unsigned flags) {
  using rc::hotkeys::Action;
  const int i = g_recording;
  if (i < 0) return;
  if (!flags) {  // Esc
    StopRecording();
    return;
  }
  const unsigned mods = flags & 15;
  const Action a = static_cast<Action>(i);
  const rc::hotkeys::Combo c{mods, a == Action::SwitchScreen ? 0u : vk};
  std::wstring why;
  if (rc::hotkeys::ModCount(mods) < 2) {
    why = L"要同时按住 Ctrl、Alt、Shift、Win 里的两个，再按一个键。";
  } else {
    const auto keys = rc::hotkeys::Load();
    for (int j = 0; j < rc::hotkeys::kCount && why.empty(); ++j) {
      if (j == i) continue;
      const Action b = static_cast<Action>(j);
      bool clash = false;
      if (b == Action::SwitchScreen) clash = keys[j].mods == mods && c.vk >= '1' && c.vk <= '8';
      else if (a == Action::SwitchScreen) clash = keys[j].mods == mods && keys[j].vk >= '1' && keys[j].vk <= '8';
      else clash = keys[j] == c;
      if (clash) why = std::format(L"这个组合键已经给了「{}」。换一个，或者先改那一个。", rc::hotkeys::Label(b));
    }
    if (why.empty() && mods == (rc::hotkeys::kCtrl | rc::hotkeys::kAlt) && c.vk == 'M')
      why = L"Ctrl+Alt+M 已用于测延迟，换一个吧。";
  }
  StopRecording();
  if (!why.empty()) {
    rc::ui::Dialog(g_wnd, rc::ui::Tone::Info, L"这个快捷键用不了", why);
    return;
  }
  rc::hotkeys::Save(a, c);
  RefreshKeyButtons();
  InvalidateRect(g_wnd, nullptr, FALSE);
}

void BuildUi() {
  g_dpi = GetDpiForWindow(g_wnd);
  g_font = MakeFont(14, FW_NORMAL);
  g_font_big = MakeFont(15, FW_SEMIBOLD);
  g_font_mid = MakeFont(15, FW_NORMAL);
  g_font_bold = MakeFont(14, FW_BOLD);
  g_font_h1 = MakeFont(22, FW_BOLD);
  g_font_small = MakeFont(12, FW_NORMAL);
  g_font_addr = MakeFont(30, FW_SEMIBOLD, L"Segoe UI");  // 设备码改用系统字体（原来 Bahnschrift）
  g_font_icon = MakeFont(16, FW_NORMAL, L"Segoe MDL2 Assets");
  g_font_icon_s = MakeFont(13, FW_NORMAL, L"Segoe MDL2 Assets");

  constexpr DWORD od = BS_OWNERDRAW | WS_TABSTOP;
  // 左侧导航
  Ctl(L"BUTTON", L"控制别的电脑", od, 0, 84, kNavW, 42, kTabClient, nullptr);
  Ctl(L"BUTTON", L"让别人控制我", od, 0, 130, kNavW, 42, kTabHost, nullptr);
  Ctl(L"BUTTON", L"快捷键", od, 0, 176, kNavW, 42, kTabKeys, nullptr);
  // 去掉左下角「打开日志文件夹」（平时用不到）。日志还在程序文件夹的 logs-机器名 里

  // ---- 控制页 ----
  auto* c = &g_client_ctrls;
  HWND hc = Ctl(L"COMBOBOX", L"", CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_VSCROLL | WS_TABSTOP, 200, 114, 330, 240, kHostCombo, c,
                g_font_mid);
  RECT cr;
  GetWindowRect(hc, &cr);
  g_combo_h = cr.bottom - cr.top;  // 下拉框高度由字体决定，按钮跟它对齐
  const int ch = MulDiv(g_combo_h, 96, g_dpi);
  Ctl(L"BUTTON", L"连接", od, 542, 114, 108, ch, kConnect, c);
  HWND pw = Ctl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 210, 185, 160, 20, kPassword, c, g_font_big);
  DarkControl(pw, L"DarkMode_CFD");
  Ctl(L"BUTTON", L"记住密码", od, 396, 180, 200, 30, kRememberPw, c);
  // 没有「屏幕数量」「全屏打开」「同步剪贴板」选项——对方几块屏就开几块、窗口打开、剪贴板一直同步
  for (int i = 0; i < 4; ++i)
    Ctl(L"BUTTON", L"", od, 200 + (i % 2) * 230, 262 + (i / 2) * 46, 220, 38, kRecent0 + i, nullptr);  // 不进控制页组：显示 / 隐藏只由 UpdateRecentCards 管
  Ctl(L"BUTTON", L"全部连接记录 ›", od, 520, 237, 130, 22, kAllHistory, c);
  for (HWND cb : {hc}) {
    DarkControl(cb, L"DarkMode_CFD");
    COMBOBOXINFO ci{sizeof(ci)};
    if (GetComboBoxInfo(cb, &ci)) {
      if (ci.hwndItem) DarkControl(ci.hwndItem, L"DarkMode_CFD");
      if (ci.hwndList) DarkControl(ci.hwndList, L"DarkMode_Explorer");
    }
  }

  // ---- 被控页 ----
  auto* h = &g_host_ctrls;
  Ctl(L"BUTTON", L"修改", od, 476, 154, 74, 26, kRefreshPw, h);
  Ctl(L"BUTTON", L"复制", od, 558, 154, 76, 26, kCopyAddr, h);
  // 没有「以管理员身份运行」「加虚拟屏」开关（管理员默认就是，虚拟屏用控制端的「+」）；
  // 只留一个「开机自动启动」= 开机不用登录就能被连 + 登录后本程序在托盘待命（自己也能马上用）
  Ctl(L"BUTTON", L"开机自动启动", od, 200, 226, 450, 28, kAutoStart, h);
  Ctl(L"BUTTON", L"开始被控", od, 200, 280, 180, 42, kStartHost, h);

  // ---- 快捷键页----
  auto* k = &g_keys_ctrls;
  for (int i = 0; i < rc::hotkeys::kCount; ++i) Ctl(L"BUTTON", L"", od, 430, 100 + i * 38, 220, 30, kKeyBtn0 + i, k);
  Ctl(L"BUTTON", L"全部恢复默认", od, 530, 100 + rc::hotkeys::kCount * 38 + 6, 120, 26, kKeysReset, k);
  RefreshKeyButtons();

  // 读回上次的设置
  g_creds = auth::LoadOrCreateCreds(&g_creds_saved);
  const std::wstring last = IniGet(L"client", L"last", L"");
  FillHistory(last);
  FillRememberedPassword(last, true);
  {
    const std::wstring p = IniGet(L"ui", L"page", L"client");
    ShowPage(p == L"host" ? kPageHost : p == L"keys" ? kPageKeys : kPageClient);
  }
  // 系统服务已经在跑（开机自动被控，或上次管理员开的）：界面显示「被控中」，停止也走服务
  const DWORD svc = ServiceState();
  if (svc == SERVICE_RUNNING || svc == SERVICE_START_PENDING) g_service_mode = true;
  g_checked[kAutoStart] = AutoStartEnabled();
  const std::wstring pending = IniGet(L"host", L"autostart_pending", L"");
  if (!pending.empty() && g_elevated) {  // 普通权限时点了开关、提权后接着做
    IniSet(L"host", L"autostart_pending", L"");
    ShowPage(kPageHost);
    SetChecked(kAutoStart, pending == L"on");
    PostMessageW(g_wnd, WM_COMMAND, MAKEWPARAM(kAutoStart, 0), 0);
  } else {
    RefreshServiceBinIfOld();
    // 开着开机自动启动、后台那份是旧版本：普通权限换不了，问一下要不要现在换（托盘启动时不问）
    const wchar_t* cl = GetCommandLineW();
    if (!g_elevated && AutoStartEnabled() && !ServiceUsable() && !wcsstr(cl, L"--tray"))
      PostMessageW(g_wnd, kMsgAskUpdateService, 0, 0);
  }
  UpdateHostStatus();
  StartProbe();
}

void CopyText(const std::wstring& s) {
  if (!OpenClipboard(g_wnd)) return;
  EmptyClipboard();
  const size_t n = (s.size() + 1) * sizeof(wchar_t);
  if (HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, n)) {
    memcpy(GlobalLock(m), s.c_str(), n);
    GlobalUnlock(m);
    if (!SetClipboardData(CF_UNICODETEXT, m)) GlobalFree(m);
  }
  CloseClipboard();
}

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE:
      g_wnd = h;
      BuildUi();
      AddTray();
      SetTimer(h, kTimerStatus, 1000, nullptr);
      return 0;
    case WM_COMMAND: {
      const int id = LOWORD(wp);
      if (IsToggle(id) && lp) SetChecked(id, !Checked(id));  // 自绘开关：点一下切换
      if (IsRecent(id)) {
        const int i = id - kRecent0;
        if (i < static_cast<int>(g_recent.size()) && !RecentOffline(id)) ConnectEntry(g_recent[i]);  // 不在线：点了不连
        return 0;
      }
      if (IsKeyBtn(id)) {
        StartRecording(id - kKeyBtn0);
        return 0;
      }
      if (g_recording >= 0 && id != kKeysReset) StopRecording();  // 录的时候点了别处：取消
      switch (id) {
        case kTabClient: ShowPage(kPageClient); break;
        case kTabKeys: ShowPage(kPageKeys); break;
        case kTabHost:
          auth::LoadCreds(&g_creds);  // 别的窗口（比如管理员那个）可能换过密码
          ShowPage(kPageHost);
          break;
        case kConnect:
        case IDOK:  // 地址框里按回车
          if (g_page == kPageClient) OnConnect();
          break;
        case kStartHost: OnStartStopHost(); break;
        case kCopyAddr:
          CopyText(std::format(L"设备码：{}\r\n连接密码：{}", auth::FormatId(g_creds.id), g_creds.password));
          SetWindowTextW(Item(kCopyAddr), L"已复制");
          SetTimer(h, kTimerCopied, 1500, nullptr);
          break;
        case kRefreshPw:
          ShowPasswordDialog();
          break;
        case kHostCombo:
          if (HIWORD(wp) == CBN_SELCHANGE) {
            const int sel = static_cast<int>(SendMessageW(Item(kHostCombo), CB_GETCURSEL, 0, 0));
            wchar_t buf[256] = {};
            if (sel >= 0 && SendMessageW(Item(kHostCombo), CB_GETLBTEXTLEN, sel, 0) < 255)
              SendMessageW(Item(kHostCombo), CB_GETLBTEXT, sel, reinterpret_cast<LPARAM>(buf));
            FillRememberedPassword(buf, true);
          } else if (HIWORD(wp) == CBN_EDITCHANGE) {
            FillRememberedPassword(GetText(Item(kHostCombo)), false);
          }
          break;
        case kOpenLogs: {
          // 从本机拷贝以管理员运行时，日志会被回写到原来的程序文件夹，打开那边（管理员进程可能看不到网络盘，
          // 交给 explorer：它会在普通用户的桌面里打开）；打不开再开本机这份
          const std::wstring local_logs = ExeDir() + L"\\logs-" + PcName();
          CreateDirectoryW(local_logs.c_str(), nullptr);
          bool opened = false;
          if (!g_origin.empty()) {
            const std::wstring arg = L"\"" + g_origin + L"\\logs-" + PcName() + L"\"";
            opened = reinterpret_cast<INT_PTR>(ShellExecuteW(h, nullptr, L"explorer.exe", arg.c_str(), nullptr,
                                                             SW_SHOWNORMAL)) > 32;
          }
          if (!opened) ShellExecuteW(h, L"open", local_logs.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
          // 开机自动被控的被控端在 %ProgramData%\RemoteControl\bin 运行，日志也在那边，一起打开
          const std::wstring svc_logs = ServiceBinDir() + L"\\logs-" + PcName();
          if (AutoStartEnabled() && GetFileAttributesW(svc_logs.c_str()) != INVALID_FILE_ATTRIBUTES)
            ShellExecuteW(h, L"open", svc_logs.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
          break;
        }
        case kAutoStart: OnAutoStartToggle(); break;
        case kKeysReset:
          StopRecording();
          rc::hotkeys::ResetAll();
          RefreshKeyButtons();
          InvalidateRect(h, nullptr, FALSE);
          break;
        case kAllHistory: ShowHistoryWindow(); break;
        case kTrayOpen:
          ShowWindow(h, SW_SHOW);
          ShowWindow(h, SW_RESTORE);
          SetForegroundWindow(h);
          break;
        case kTrayStopExit:
          StopHostAny();  // 托盘里明确选了「停止被控并退出」：开机自动被控的服务也停（下次开机还会自动起来）
          DestroyWindow(h);
          break;
      }
      return 0;
    }
    case kMsgQuitForUpgrade:  // 新版本打开了：我退出（托盘图标在 WM_DESTROY 里删）
      DestroyWindow(h);
      return 0;
    case kMsgResolved:
      OnResolved(reinterpret_cast<Found*>(lp));
      return 0;
    case kMsgOnline:
      OnProbeResult(reinterpret_cast<ProbeResult*>(lp));
      return 0;
    case kMsgAskUpdateService:
      if (rc::ui::Dialog(h, rc::ui::Tone::Ask, L"后台被控端要更新",
                         L"Windows 会再确认一次，点「是」。正在进行的远程连接会断开一下。", L"更新", L"以后再说") &&
          RelaunchElevated())
        DestroyWindow(h);
      return 0;
    case kMsgKeyRecorded:
      OnKeyRecorded(static_cast<unsigned>(wp), static_cast<unsigned>(lp));
      return 0;
    case WM_ACTIVATE:
      if (LOWORD(wp) == WA_INACTIVE && g_recording >= 0) StopRecording();  // 切到别的窗口：不再录
      break;
    case WM_DRAWITEM:
      DrawItem(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
      return TRUE;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT r;
      GetClientRect(h, &r);
      Paint(dc, r);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_TIMER:
      if (wp == kTimerCopied) {
        KillTimer(h, kTimerCopied);
        SetWindowTextW(Item(kCopyAddr), L"复制");
      } else if (wp == kTimerStatus) {
        UpdateHostStatus();
        if (g_page == kPageClient && IsWindowVisible(h) && !IsIconic(h)) {
          static ULONGLONG last_probe = 0;
          if (GetTickCount64() - last_probe > 8'000) {
            last_probe = GetTickCount64();
            StartProbe();
          }
        }
        if (g_host_page && IsWindowVisible(h)) {
          static ULONGLONG last = 0;  // 地址每 10 秒刷新一次（插拔网线、Tailscale 上下线）
          if (GetTickCount64() - last > 10'000) {
            last = GetTickCount64();
            auto a = LocalAddrList();
            bool same = a.size() == g_addrs.size();
            for (size_t i = 0; same && i < a.size(); ++i) same = a[i].ip == g_addrs[i].ip && a[i].name == g_addrs[i].name;
            if (!same) {
              g_addrs = std::move(a);
              InvalidateRect(h, nullptr, FALSE);
            }
          }
        }
      }
      return 0;
    case kMsgTray:
      if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_LBUTTONDBLCLK) {
        SendMessageW(h, WM_COMMAND, kTrayOpen, 0);
      } else if (LOWORD(lp) == WM_RBUTTONUP) {
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING, kTrayOpen, L"打开");
        AppendMenuW(m, MF_STRING, kOpenLogs, L"打开日志文件夹");  // 主窗口去掉了这个按钮，出问题要发日志时从托盘找
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, kTrayStopExit, HostRunning() ? L"停止被控并退出" : L"退出");
        POINT pt;
        GetCursorPos(&pt);
        SetForegroundWindow(h);
        TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
        DestroyMenu(m);
      }
      return 0;
    case WM_CLOSE:
      if (HostRunning()) {  // 被控中：关窗口只是缩到托盘，别人还能连
        ShowWindow(h, SW_HIDE);
        g_tray.uFlags |= NIF_INFO;
        wcscpy_s(g_tray.szInfoTitle, L"BlinkDesk 仍在后台被控");
        wcscpy_s(g_tray.szInfo, L"要停止，请右键托盘图标 →「停止被控并退出」");
        Shell_NotifyIconW(NIM_MODIFY, &g_tray);
        g_tray.uFlags &= ~NIF_INFO;
        return 0;
      }
      DestroyWindow(h);
      return 0;
    case WM_DPICHANGED: {
      auto* r = reinterpret_cast<RECT*>(lp);
      SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
      HDC dc = reinterpret_cast<HDC>(wp);
      SetTextColor(dc, Cr(col::kText));
      SetBkColor(dc, Cr(col::kInput));
      return reinterpret_cast<LRESULT>(g_br_input);
    }
    case WM_CTLCOLORBTN:  // 自绘按钮在画之前系统会先用这个刷子擦底：默认是白色，就是那一下白框
      return reinterpret_cast<LRESULT>(g_br_bg);
    case WM_CTLCOLORSTATIC: {  // 禁用的输入框也走这里
      HDC dc = reinterpret_cast<HDC>(wp);
      SetTextColor(dc, Cr(col::kText));
      SetBkColor(dc, Cr(col::kBg));
      return reinterpret_cast<LRESULT>(g_br_bg);
    }
    case WM_DESTROY:
      // 关掉界面就停止被控（包括服务方式）；开着「开机自动被控」时服务留着，没人在电脑前也能连
      if (!(g_service_mode && AutoStartEnabled())) StopHostAny();
      if (g_tray_added) Shell_NotifyIconW(NIM_DELETE, &g_tray);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdline, int show) {
  {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
      const std::wstring a = argv[i];
      if (a == L"--log-mirror" && i + 2 < argc) {
        const std::wstring local_dir = argv[i + 1];
        HANDLE ev = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(argv[i + 2], nullptr, 10)));
        const std::wstring dst = i + 3 < argc ? argv[i + 3] : L"";
        LocalFree(argv);
        return RunLogMirror(local_dir, ev, dst);
      }
      if (a == L"--origin" && i + 1 < argc) g_origin = argv[++i];
    }
    if (argv) LocalFree(argv);
  }
  // 从网络共享文件夹打开 → 拷到本机再运行
  ReplaceOlderInstance();  // 内部版本 39
  if (RelaunchFromLocalCopy(cmdline)) return 0;
  // 只开一个界面：再次双击就把已有的窗口叫出来
  g_single = CreateMutexW(nullptr, TRUE, L"RemoteControl.App.Single");
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    if (HWND w = FindWindowW(L"RemoteControlApp", nullptr)) {
      ShowWindow(w, SW_SHOW);
      ShowWindow(w, SW_RESTORE);
      SetForegroundWindow(w);
    }
    return 0;
  }
  g_elevated = IsElevatedProcess();
  // 界面本身不再每次以管理员打开（被控端走系统服务），只在装 / 更新服务时提权一次
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES};
  InitCommonControlsEx(&icc);
  g_inst = inst;
  Gdiplus::GdiplusStartupInput gsi;
  ULONG_PTR gdip_token = 0;
  Gdiplus::GdiplusStartup(&gdip_token, &gsi, nullptr);
  InitDarkMode();
  g_br_bg = CreateSolidBrush(Cr(col::kBg));
  g_br_input = CreateSolidBrush(Cr(col::kInput));
  // 作业对象：本程序退出（包括被强制结束）时，rc-host 和它的子进程一起结束
  g_job = CreateJobObjectW(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
  jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (g_job) SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &jl, sizeof(jl));

  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = g_br_bg;
  wc.hIcon = AppIcon(GetSystemMetrics(SM_CXICON));
  wc.hIconSm = AppIcon(GetSystemMetrics(SM_CXSMICON));
  if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wc.lpszClassName = L"RemoteControlApp";
  RegisterClassExW(&wc);

  // 先按 96 DPI 建，WM_CREATE 里按实际 DPI 布局，再把窗口调到合适大小
  constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
  HWND w = CreateWindowExW(0, wc.lpszClassName, g_elevated ? L"BlinkDesk · 管理员" : L"BlinkDesk", kStyle,
                           CW_USEDEFAULT, CW_USEDEFAULT, 700, 470, nullptr, nullptr, inst, nullptr);
  SetPropW(w, L"rc.build", reinterpret_cast<HANDLE>(static_cast<INT_PTR>(kAppBuild)));  // 新版本打开时据此判断要不要换掉我
  {  // 深色标题栏（Windows 10 20H1 起是 20，更早是 19）
    BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(w, 20, &dark, sizeof(dark)))) DwmSetWindowAttribute(w, 19, &dark, sizeof(dark));
  }
  RECT r{0, 0, S(kClientW), S(kClientH)};
  AdjustWindowRectExForDpi(&r, kStyle, FALSE, 0, g_dpi);
  SetWindowPos(w, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
  // --tray：开机自动启动时，登录后在托盘待命，不弹窗口
  ShowWindow(w, cmdline && wcsstr(cmdline, L"--tray") ? SW_HIDE : show);
  // 从「开始 / 停止被控要管理员」重新打开的：直接切到被控页并接着做
  if (cmdline && (wcsstr(cmdline, L"--start-host") || wcsstr(cmdline, L"--stop-host")) && g_elevated) {
    PostMessageW(w, WM_COMMAND, kTabHost, 0);
    PostMessageW(w, WM_COMMAND, kStartHost, 0);
  }

  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    if (IsDialogMessageW(w, &m)) continue;  // Tab 切换焦点、回车触发默认按钮
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  if (g_single) CloseHandle(g_single);
  Gdiplus::GdiplusShutdown(gdip_token);
  return 0;
}
