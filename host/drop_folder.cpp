#include "host/drop_folder.h"

#include <ole2.h>
#include <exdisp.h>
#include <sddl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <wtsapi32.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>

#include "common/log.h"
#pragma comment(lib, "advapi32.lib")

namespace rc::host {

using Microsoft::WRL::ComPtr;

bool RunningAsSystem() {
  static const bool sys = [] {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    BYTE buf[256];
    DWORD n = 0;
    bool s = false;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n))
      s = IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, WinLocalSystemSid) != FALSE;
    CloseHandle(tok);
    return s;
  }();
  return sys;
}

std::wstring UserDesktop() {
  HANDLE tok = nullptr;
  if (RunningAsSystem()) {
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    if (!WTSQueryUserToken(sid, &tok)) tok = nullptr;
  }
  PWSTR p = nullptr;
  std::wstring out;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, tok, &p)) && p) out = p;
  if (p) CoTaskMemFree(p);
  if (tok) CloseHandle(tok);
  return out;
}

namespace {

bool Writable(const std::wstring& dir) {
  const DWORD a = GetFileAttributesW(dir.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// 资源管理器窗口 top 正打开的文件夹
std::wstring ExplorerFolder(HWND top) {
  ComPtr<IShellWindows> sw;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw)))) return {};
  long n = 0;
  sw->get_Count(&n);
  // Win11 一个窗口里有好几个标签，每个标签都是一项、HWND 都是同一个顶层窗口：取正显示的那个标签
  std::wstring first, visible;
  for (long i = 0; i < n; ++i) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = i;
    ComPtr<IDispatch> disp;
    if (FAILED(sw->Item(v, &disp)) || !disp) continue;
    ComPtr<IWebBrowserApp> app;
    if (FAILED(disp.As(&app))) continue;
    SHANDLE_PTR h = 0;
    if (FAILED(app->get_HWND(&h)) || reinterpret_cast<HWND>(h) != top) continue;
    ComPtr<IServiceProvider> sp;
    ComPtr<IShellBrowser> sb;
    ComPtr<IShellView> view;
    ComPtr<IFolderView> fv;
    ComPtr<IPersistFolder2> pf;
    if (FAILED(app.As(&sp)) || FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&sb))) ||
        FAILED(sb->QueryActiveShellView(&view)) || FAILED(view.As(&fv)) || FAILED(fv->GetFolder(IID_PPV_ARGS(&pf))))
      continue;
    PIDLIST_ABSOLUTE pidl = nullptr;
    std::wstring out;
    if (SUCCEEDED(pf->GetCurFolder(&pidl)) && pidl) {
      wchar_t path[MAX_PATH * 4] = {};
      if (SHGetPathFromIDListEx(pidl, path, static_cast<DWORD>(std::size(path)), GPFIDL_DEFAULT)) out = path;
      CoTaskMemFree(pidl);
    }
    if (out.empty()) continue;
    if (first.empty()) first = out;
    HWND tab = nullptr;  // 标签自己的窗口（ShellTabWindowClass），没显示的标签是隐藏的
    if (SUCCEEDED(sb->GetWindow(&tab)) && tab && IsWindowVisible(tab) && visible.empty()) visible = out;
  }
  return visible.empty() ? first : visible;
}

// 系统服务 / 管理员方式下 IShellWindows 连不到用户的资源管理器（用户：拖到哪个文件夹都进了桌面），
// 改读地址栏：Breadcrumb Parent 下面的 ToolbarWindow32，文字是「地址: C:\…」。跨进程读窗口文字，高权限读低权限没有限制
HWND FindChildByClass(HWND parent, const wchar_t* cls) {
  struct Ctx {
    const wchar_t* cls;
    HWND found;
  } ctx{cls, nullptr};
  EnumChildWindows(
      parent,
      [](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        wchar_t n[64] = {};
        GetClassNameW(h, n, 64);
        if (wcscmp(n, c->cls) == 0) {
          c->found = h;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&ctx));
  return ctx.found;
}

std::wstring ExplorerFolderFromAddressBar(HWND top) {
  HWND crumb = FindChildByClass(top, L"Breadcrumb Parent");
  HWND bar = crumb ? FindChildByClass(crumb, L"ToolbarWindow32") : nullptr;
  if (!bar) return {};
  wchar_t text[MAX_PATH * 2] = {};
  DWORD_PTR got = 0;
  if (!SendMessageTimeoutW(bar, WM_GETTEXT, std::size(text), reinterpret_cast<LPARAM>(text), SMTO_ABORTIFHUNG, 500, &got))
    return {};
  return PathFromAddressText(text);
}

// 鼠标下面那个图标的名字（资源管理器 / 桌面的列表项）。不在图标上返回空
std::wstring ItemNameAtPoint(POINT pt) {
  ComPtr<IUIAutomation> uia;
  if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia)))) return {};
  ComPtr<IUIAutomationElement> el;
  if (FAILED(uia->ElementFromPoint(pt, &el)) || !el) return {};
  ComPtr<IUIAutomationTreeWalker> walker;
  uia->get_ControlViewWalker(&walker);
  for (int depth = 0; el && depth < 4; ++depth) {
    CONTROLTYPEID type = 0;
    el->get_CurrentControlType(&type);
    if (type == UIA_ListItemControlTypeId || type == UIA_DataItemControlTypeId) {
      BSTR name = nullptr;
      std::wstring out;
      if (SUCCEEDED(el->get_CurrentName(&name)) && name) out.assign(name, SysStringLen(name));
      if (name) SysFreeString(name);
      return out;
    }
    if (type == UIA_ListControlTypeId || type == UIA_WindowControlTypeId || type == UIA_PaneControlTypeId || !walker) break;
    ComPtr<IUIAutomationElement> parent;
    if (FAILED(walker->GetParentElement(el.Get(), &parent))) break;
    el = parent;
  }
  return {};
}

std::wstring PublicDesktop() {
  PWSTR p = nullptr;
  std::wstring out;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_PublicDesktop, 0, nullptr, &p)) && p) out = p;
  if (p) CoTaskMemFree(p);
  return out;
}

// base 里叫 name 的子文件夹（名字里不能有路径符号；不存在或不是文件夹返回空）
std::wstring SubFolder(const std::wstring& base, const std::wstring& name) {
  if (base.empty() || name.empty() || name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos || name == L"." || name == L"..")
    return {};
  std::wstring p = base;
  if (p.back() != L'\\') p += L'\\';
  p += name;
  return Writable(p) ? p : std::wstring();
}

}  // namespace

namespace {

std::string U8(const std::wstring& w) { return log::Narrow(w); }

std::wstring W(const std::string& s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// 在本进程里找落点。diag 收集给日志的说明（帮手进程里没有日志，带回去由被控端记）
std::wstring ResolveDrop(POINT pt, std::wstring* where, std::vector<std::string>* diag) {
  HWND w = WindowFromPoint(pt);
  HWND top = w ? GetAncestor(w, GA_ROOT) : nullptr;
  wchar_t cls[64] = {};
  if (top) GetClassNameW(top, cls, 64);
  const bool explorer = wcscmp(cls, L"CabinetWClass") == 0;
  const bool desktop = wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0;
  const std::wstring item = explorer || desktop ? ItemNameAtPoint(pt) : std::wstring();
  diag->push_back(std::format("落点 ({},{})，下面是「{}」窗口{}{}{}", pt.x, pt.y, U8(cls), item.empty() ? "" : "，鼠标下的图标「",
                              U8(item), item.empty() ? "" : "」"));
  if (explorer) {
    // RC_DROP_NO_SHELL=1：测试用，跳过 Shell 直接读地址栏
    wchar_t ns[4] = {};
    const bool no_shell = GetEnvironmentVariableW(L"RC_DROP_NO_SHELL", ns, 4) && ns[0] == L'1';
    std::wstring f = no_shell ? std::wstring() : ExplorerFolder(top);
    const char* how = "Shell";
    if (f.empty() || !Writable(f)) {
      f = ExplorerFolderFromAddressBar(top);
      how = "地址栏";
    }
    if (!f.empty() && Writable(f)) {
      *where = L"鼠标所在的文件夹";
      if (std::wstring sub = SubFolder(f, item); !sub.empty()) {
        diag->push_back(std::format("落在资源管理器里的文件夹图标「{}」上（{}）", U8(item), how));
        return sub;
      }
      diag->push_back(std::format("落在资源管理器窗口里（{} 取到的文件夹）", how));
      return f;
    }
    wchar_t title[128] = {};
    GetWindowTextW(top, title, 128);
    diag->push_back(std::format("落点是资源管理器窗口「{}」，但取不到它的文件夹（{}），改放桌面", U8(title),
                                f.empty() ? "Shell 和地址栏都没取到，可能是「此电脑」这种特殊位置" : "不是能写的普通文件夹"));
  }
  const std::wstring d = UserDesktop();
  if (desktop && !item.empty()) {
    std::wstring sub = SubFolder(d, item);
    if (sub.empty()) sub = SubFolder(PublicDesktop(), item);
    if (!sub.empty()) {
      diag->push_back(std::format("落在桌面上的文件夹图标「{}」上", U8(item)));
      *where = L"鼠标所在的文件夹";
      return sub;
    }
  }
  *where = L"桌面";
  return Writable(d) ? d : std::wstring();
}

bool SelfElevated() {
  static const bool e = [] {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION te{};
    DWORD n = 0;
    const bool r = GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &n) && te.TokenIsElevated;
    CloseHandle(tok);
    return r;
  }();
  return e;
}

// 落点窗口所属进程（资源管理器）的令牌，复制成能起进程的主令牌
HANDLE UserTokenFor(HWND top, std::string* why) {
  DWORD pid = 0;
  if (top) GetWindowThreadProcessId(top, &pid);
  if (!pid) {
    if (HWND shell = GetShellWindow()) GetWindowThreadProcessId(shell, &pid);
  }
  if (!pid) {
    *why = "找不到资源管理器进程";
    return nullptr;
  }
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!p) {
    *why = std::format("打不开进程 {}（{}）", pid, GetLastError());
    return nullptr;
  }
  HANDLE tok = nullptr, dup = nullptr;
  if (!OpenProcessToken(p, TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &tok)) {
    *why = std::format("拿不到进程 {} 的令牌（{}）", pid, GetLastError());
  } else if (!DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &dup)) {
    *why = std::format("复制令牌失败（{}）", GetLastError());
    dup = nullptr;
  }
  if (tok) CloseHandle(tok);
  CloseHandle(p);
  return dup;
}

// 以资源管理器的用户身份起 rc-host.exe <mode> x y 管道名，把它写回管道的文字读回来。false = 帮手没跑成（调用方自己再试）
bool RunHelper(const wchar_t* mode, POINT pt, std::string* result, std::vector<std::string>* diag) {
  HWND w = WindowFromPoint(pt);
  HWND top = w ? GetAncestor(w, GA_ROOT) : nullptr;
  std::string why;
  HANDLE tok = UserTokenFor(top, &why);
  if (!tok) {
    diag->push_back("小帮手没起：" + why);
    return false;
  }
  static std::atomic<int> seq{0};
  const std::wstring pipe = std::format(L"\\\\.\\pipe\\BlinkDesk.Drop.{}.{}", GetCurrentProcessId(), ++seq);
  // 管道权限：交互登录用户、SYSTEM、管理员可读写；帮手是中等完整性，标签放到「中」以下也能写
  PSECURITY_DESCRIPTOR sd = nullptr;
  ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;IU)(A;;GA;;;SY)(A;;GA;;;BA)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &sd,
                                                       nullptr);
  SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
  HANDLE hp = CreateNamedPipeW(pipe.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 64 * 1024, 0,
                               sd ? &sa : nullptr);
  if (sd) LocalFree(sd);
  if (hp == INVALID_HANDLE_VALUE) {
    diag->push_back(std::format("小帮手没起：建管道失败（{}）", GetLastError()));
    CloseHandle(tok);
    return false;
  }
  OVERLAPPED ov{};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ConnectNamedPipe(hp, &ov);  // 异步等帮手连上（ERROR_IO_PENDING / ERROR_PIPE_CONNECTED 都正常）

  wchar_t exe[MAX_PATH * 2] = {};
  GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
  std::wstring cmd = std::format(L"\"{}\" {} {} {} \"{}\"", exe, mode, pt.x, pt.y, pipe);
  STARTUPINFOW si{sizeof(si)};
  wchar_t desk[] = L"winsta0\\default";
  si.lpDesktop = desk;
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi{};
  BOOL started = CreateProcessAsUserW(tok, nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  DWORD err = started ? 0 : GetLastError();
  if (!started) {  // 管理员方式（不是 SYSTEM）没有「替换进程令牌」特权，换这个（要「模拟」特权，管理员有）
    started = CreateProcessWithTokenW(tok, 0, nullptr, cmd.data(), CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (!started) err = GetLastError();
  }
  if (!started && !RunningAsSystem() && !SelfElevated()) {  // 测试开关 RC_DROP_HELPER=1：普通方式没有特权，直接以自己身份起
    started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (!started) err = GetLastError();
  }
  CloseHandle(tok);
  std::string out;
  if (!started) {
    diag->push_back(std::format("小帮手没起：起进程失败（{}）", err));
  } else {
    const DWORD wr = WaitForSingleObject(pi.hProcess, 5000);
    if (wr != WAIT_OBJECT_0) {
      TerminateProcess(pi.hProcess, 1);
      diag->push_back("小帮手 5 秒没回结果，已结束它");
    } else {  // 帮手已经写完退出：管道里的数据还在，读到断开为止
      char buf[4096];
      for (;;) {
        DWORD got = 0;
        OVERLAPPED ro{};
        ro.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL r = ReadFile(hp, buf, sizeof(buf), nullptr, &ro);
        if (!r && GetLastError() == ERROR_IO_PENDING) {
          if (WaitForSingleObject(ro.hEvent, 500) != WAIT_OBJECT_0) CancelIoEx(hp, &ro);
          r = GetOverlappedResult(hp, &ro, &got, TRUE);
        } else if (r) {
          GetOverlappedResult(hp, &ro, &got, FALSE);
        }
        CloseHandle(ro.hEvent);
        if (!r || !got) break;
        out.append(buf, got);
      }
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  CancelIoEx(hp, &ov);
  CloseHandle(ov.hEvent);
  CloseHandle(hp);
  if (out.empty()) {
    if (started) diag->push_back("小帮手没写回结果");
    return false;
  }
  *result = std::move(out);
  return true;
}

std::vector<std::string> Lines(const std::string& out) {
  std::vector<std::string> lines;
  size_t s = 0;
  while (s <= out.size()) {
    const size_t e = out.find('\n', s);
    lines.push_back(out.substr(s, e == std::string::npos ? std::string::npos : e - s));
    if (e == std::string::npos) break;
    s = e + 1;
  }
  return lines;
}

// 以资源管理器的用户身份起 rc-host.exe --drop-query 找落点。ok=false 表示帮手没跑成（调用方自己再试）
std::wstring QueryViaHelper(POINT pt, std::wstring* where, std::vector<std::string>* diag, bool* ok) {
  *ok = false;
  std::string out;
  if (!RunHelper(L"--drop-query", pt, &out, diag)) return {};
  // 格式：第 1 行 kind（0 没地方 / 1 桌面 / 2 文件夹），第 2 行路径，后面是说明
  const std::vector<std::string> lines = Lines(out);
  if (lines.size() < 2) return {};
  for (size_t i = 2; i < lines.size(); ++i)
    if (!lines[i].empty()) diag->push_back(lines[i]);
  diag->push_back("（以用户身份的小帮手查的）");
  *ok = true;
  const std::wstring path = W(lines[1]);
  *where = lines[0] == "2" ? L"鼠标所在的文件夹" : L"桌面";
  return Writable(path) ? path : std::wstring();
}

}  // namespace

std::wstring FolderAtPoint(POINT pt, std::wstring* where) {
  std::vector<std::string> diag;
  std::wstring f;
  bool ok = false;
  wchar_t hv[4] = {};
  const bool force = GetEnvironmentVariableW(L"RC_DROP_HELPER", hv, 4) && hv[0] == L'1';  // 测试开关：普通方式也走小帮手
  if (RunningAsSystem() || SelfElevated() || force) f = QueryViaHelper(pt, where, &diag, &ok);
  if (!ok) f = ResolveDrop(pt, where, &diag);
  for (const auto& d : diag) log::Conn("文件传输：{}", d);
  return f;
}

int DropQueryMain(const wchar_t* x, const wchar_t* y, const wchar_t* pipe) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // 和被控端一样用物理像素
  const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const POINT pt{_wtoi(x), _wtoi(y)};
  std::vector<std::string> diag;
  std::wstring where;
  const std::wstring f = ResolveDrop(pt, &where, &diag);
  std::string out = std::format("{}\n{}\n", f.empty() ? 0 : (where == L"桌面" ? 1 : 2), U8(f));
  for (const auto& d : diag) out += d + "\n";
  HANDLE h = CreateFileW(pipe, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD put = 0;
    WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &put, nullptr);
    CloseHandle(h);
  }
  if (SUCCEEDED(co)) CoUninitialize();
  return h != INVALID_HANDLE_VALUE ? 0 : 2;
}

// ---- 从被控端拖文件出来：拖的是哪些文件----
namespace {

bool InShellView(HWND w) {
  for (HWND p = w; p; p = GetParent(p)) {
    wchar_t c[64] = {};
    GetClassNameW(p, c, 64);
    if (wcscmp(c, L"SHELLDLL_DefView") == 0) return true;
  }
  return false;
}

ComPtr<IFolderView2> ViewOf(IDispatch* disp, ComPtr<IShellBrowser>* sb_out) {
  ComPtr<IServiceProvider> sp;
  ComPtr<IShellBrowser> sb;
  ComPtr<IShellView> v;
  ComPtr<IFolderView2> fv;
  if (!disp || FAILED(disp->QueryInterface(IID_PPV_ARGS(&sp))) ||
      FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&sb))) || FAILED(sb->QueryActiveShellView(&v)) ||
      FAILED(v.As(&fv)))
    return nullptr;
  if (sb_out) *sb_out = sb;
  return fv;
}

// 起点所在的那个文件列表（资源管理器窗口的哪个标签 / 桌面）
ComPtr<IFolderView2> FolderViewAt(HWND w, HWND top, bool desktop) {
  ComPtr<IShellWindows> sw;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw)))) return nullptr;
  if (desktop) {
    VARIANT loc, empty;
    VariantInit(&loc);
    VariantInit(&empty);
    loc.vt = VT_I4;
    loc.lVal = CSIDL_DESKTOP;
    long hwnd = 0;
    ComPtr<IDispatch> disp;
    if (FAILED(sw->FindWindowSW(&loc, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &disp)) || !disp) return nullptr;
    return ViewOf(disp.Get(), nullptr);
  }
  long n = 0;
  sw->get_Count(&n);
  ComPtr<IFolderView2> visible, first;
  for (long i = 0; i < n; ++i) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = i;
    ComPtr<IDispatch> disp;
    if (FAILED(sw->Item(v, &disp)) || !disp) continue;
    ComPtr<IWebBrowserApp> app;
    if (FAILED(disp.As(&app))) continue;
    SHANDLE_PTR h = 0;
    if (FAILED(app->get_HWND(&h)) || reinterpret_cast<HWND>(h) != top) continue;
    ComPtr<IShellBrowser> sb;
    ComPtr<IFolderView2> fv = ViewOf(disp.Get(), &sb);
    if (!fv) continue;
    HWND tab = nullptr;  // Win11 一个窗口好几个标签：起点在哪个标签里就是哪个
    if (SUCCEEDED(sb->GetWindow(&tab)) && tab && (tab == w || IsChild(tab, w))) return fv;
    if (tab && IsWindowVisible(tab) && !visible) visible = fv;
    if (!first) first = fv;
  }
  return visible ? visible : first;
}

std::wstring FileNameOf(const std::wstring& p) {
  const size_t s = p.find_last_of(L'\\');
  return s == std::wstring::npos ? p : p.substr(s + 1);
}

// 起点 pt 下面是资源管理器 / 桌面的一个文件图标、而且它是选中的 → 选中的那些文件就是拖着的
std::vector<std::wstring> ResolveDrag(POINT pt, std::vector<std::string>* diag) {
  HWND w = WindowFromPoint(pt);
  HWND top = w ? GetAncestor(w, GA_ROOT) : nullptr;
  wchar_t cls[64] = {};
  if (top) GetClassNameW(top, cls, 64);
  const bool explorer = wcscmp(cls, L"CabinetWClass") == 0;
  const bool desktop = wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0;
  if ((!explorer && !desktop) || !InShellView(w)) {
    diag->push_back(std::format("拖动起点 ({},{}) 在「{}」窗口上，不是资源管理器或桌面的文件列表", pt.x, pt.y, U8(cls)));
    return {};
  }
  const std::wstring item = ItemNameAtPoint(pt);
  if (item.empty()) {
    diag->push_back(std::format("拖动起点 ({},{}) 不在文件图标上（可能是在框选）", pt.x, pt.y));
    return {};
  }
  ComPtr<IFolderView2> fv = FolderViewAt(w, top, desktop);
  ComPtr<IShellItemArray> sel;
  if (!fv || FAILED(fv->GetSelection(FALSE, &sel)) || !sel) {
    diag->push_back(std::format("问不到{}的选中项", desktop ? "桌面" : "资源管理器"));
    return {};
  }
  DWORD n = 0;
  sel->GetCount(&n);
  std::vector<std::wstring> paths;
  bool hit = false;
  int not_file = 0;
  for (DWORD i = 0; i < n; ++i) {
    ComPtr<IShellItem> it;
    if (FAILED(sel->GetItemAt(i, &it))) continue;
    PWSTR p = nullptr, nm = nullptr;
    if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
      paths.push_back(p);
      if (FileNameOf(p) == item) hit = true;
    } else {
      ++not_file;
    }
    if (SUCCEEDED(it->GetDisplayName(SIGDN_NORMALDISPLAY, &nm)) && nm && item == nm) hit = true;
    if (p) CoTaskMemFree(p);
    if (nm) CoTaskMemFree(nm);
  }
  if (!hit) {
    diag->push_back(std::format("拖动起点的图标「{}」不在选中的 {} 项里，不当成拖文件", U8(item), n));
    return {};
  }
  diag->push_back(std::format("从{}拖出选中的 {} 项（起点图标「{}」{}）", desktop ? "桌面" : "资源管理器", paths.size(), U8(item),
                              not_file ? std::format("，另有 {} 项不是普通文件，跳过", not_file) : ""));
  return paths;
}

}  // namespace

std::vector<std::wstring> DraggedFilesAt(POINT pt) {
  std::vector<std::string> diag;
  std::vector<std::wstring> paths;
  bool ok = false;
  wchar_t hv[4] = {};
  const bool force = GetEnvironmentVariableW(L"RC_DROP_HELPER", hv, 4) && hv[0] == L'1';
  if (RunningAsSystem() || SelfElevated() || force) {
    std::string out;
    if (RunHelper(L"--drag-query", pt, &out, &diag)) {
      // 格式：第 1 行项数，接着每行一个路径，后面是说明
      const std::vector<std::string> lines = Lines(out);
      const size_t cnt = lines.empty() ? 0 : static_cast<size_t>(std::strtoul(lines[0].c_str(), nullptr, 10));
      if (!lines.empty() && cnt + 1 <= lines.size()) {
        ok = true;
        for (size_t i = 1; i <= cnt; ++i)
          if (!lines[i].empty()) paths.push_back(W(lines[i]));
        for (size_t i = cnt + 1; i < lines.size(); ++i)
          if (!lines[i].empty()) diag.push_back(lines[i]);
        diag.push_back("（以用户身份的小帮手查的）");
      }
    }
  }
  if (!ok) paths = ResolveDrag(pt, &diag);
  for (const auto& d : diag) log::Conn("拖出：{}", d);
  return paths;
}

int DragQueryMain(const wchar_t* x, const wchar_t* y, const wchar_t* pipe) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const POINT pt{_wtoi(x), _wtoi(y)};
  std::vector<std::string> diag;
  const std::vector<std::wstring> paths = ResolveDrag(pt, &diag);
  std::string out = std::format("{}\n", paths.size());
  for (const auto& p : paths) out += U8(p) + "\n";
  for (const auto& d : diag) out += d + "\n";
  HANDLE h = pipe[0] ? CreateFileW(pipe, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr) : INVALID_HANDLE_VALUE;
  if (h != INVALID_HANDLE_VALUE) {
    DWORD put = 0;
    WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &put, nullptr);
    CloseHandle(h);
  } else {  // 测试：管道名给 - 就打到标准输出
    fwrite(out.data(), 1, out.size(), stdout);
  }
  if (SUCCEEDED(co)) CoUninitialize();
  return 0;
}

void InitComSecurityIfSystem() {
  if (!RunningAsSystem()) return;
  const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  // 交互登录用户（资源管理器）、SYSTEM、管理员可以调本进程的 COM 对象；完整性标签放到「中」，普通程序能调进来
  PSECURITY_DESCRIPTOR rel = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:SYG:SYD:(A;;0x3;;;IU)(A;;0x3;;;SY)(A;;0x3;;;BA)S:(ML;;NX;;;ME)",
                                                            SDDL_REVISION_1, &rel, nullptr)) {
    log::Warn("COM 权限：SDDL 转换失败 {}", GetLastError());
    return;
  }
  // CoInitializeSecurity 要绝对格式
  DWORD sd = 0, dacl = 0, sacl = 0, owner = 0, group = 0;
  MakeAbsoluteSD(rel, nullptr, &sd, nullptr, &dacl, nullptr, &sacl, nullptr, &owner, nullptr, &group);
  std::vector<BYTE> bsd(sd), bdacl(dacl ? dacl : 1), bsacl(sacl ? sacl : 1), bown(owner ? owner : 1), bgrp(group ? group : 1);
  auto* abs = reinterpret_cast<PSECURITY_DESCRIPTOR>(bsd.data());
  if (!MakeAbsoluteSD(rel, abs, &sd, reinterpret_cast<PACL>(bdacl.data()), &dacl, reinterpret_cast<PACL>(bsacl.data()), &sacl,
                      bown.data(), &owner, bgrp.data(), &group)) {
    log::Warn("COM 权限：转绝对格式失败 {}", GetLastError());
    LocalFree(rel);
    return;
  }
  const HRESULT hr = CoInitializeSecurity(abs, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IDENTIFY,
                                          nullptr, EOAC_NONE, nullptr);
  log::Info("COM 权限（系统服务方式，给资源管理器粘贴远程文件用）：0x{:08X}", static_cast<uint32_t>(hr));
  LocalFree(rel);
  (void)co;  // 主线程保持 COM 初始化到退出
}

}  // namespace rc::host
