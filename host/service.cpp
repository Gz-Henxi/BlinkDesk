#include "host/service.h"

#include <windows.h>

#include <string>

#include "common/log.h"

namespace rc::host {

namespace {

SERVICE_STATUS_HANDLE g_status_handle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stop_event = nullptr;
std::wstring g_child_args;

void Report(DWORD state, DWORD exit_code = NO_ERROR) {
  g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  g_status.dwCurrentState = state;
  g_status.dwWin32ExitCode = exit_code;
  g_status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
  g_status.dwWaitHint = state == SERVICE_RUNNING || state == SERVICE_STOPPED ? 0 : 5000;
  SetServiceStatus(g_status_handle, &g_status);
}

DWORD WINAPI Handler(DWORD ctrl, DWORD, void*, void*) {
  if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
    Report(SERVICE_STOP_PENDING);
    SetEvent(g_stop_event);
  }
  return NO_ERROR;
}

std::wstring SelfPath() {
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  return std::wstring(buf, n);
}

// 在指定会话的用户桌面上，以本服务的 SYSTEM 身份启动 rc-host（普通参数，不带 --service）
HANDLE SpawnInSession(DWORD session) {
  HANDLE self_tok = nullptr, tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT |
                                                 TOKEN_ADJUST_SESSIONID,
                        &self_tok)) {
    log::Error("服务：打开自身令牌失败 {}", GetLastError());
    return nullptr;
  }
  const bool dup = DuplicateTokenEx(self_tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &tok);
  CloseHandle(self_tok);
  if (!dup) {
    log::Error("服务：复制令牌失败 {}", GetLastError());
    return nullptr;
  }
  if (!SetTokenInformation(tok, TokenSessionId, &session, sizeof(session))) {
    log::Error("服务：设置会话 {} 失败 {}", session, GetLastError());
    CloseHandle(tok);
    return nullptr;
  }
  const std::wstring exe = SelfPath();
  const std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
  std::wstring cmd = L"\"" + exe + L"\" " + g_child_args;
  STARTUPINFOW si{sizeof(si)};
  wchar_t desktop[] = L"winsta0\\default";
  si.lpDesktop = desktop;
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessAsUserW(tok, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                                       dir.c_str(), &si, &pi);
  CloseHandle(tok);
  if (!ok) {
    log::Error("服务：在会话 {} 启动被控端失败 {}", session, GetLastError());
    return nullptr;
  }
  CloseHandle(pi.hThread);
  log::Info("服务：已在会话 {} 以 SYSTEM 身份启动被控端（进程 {}）", session, pi.dwProcessId);
  return pi.hProcess;
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
  g_status_handle = RegisterServiceCtrlHandlerExW(kServiceName, Handler, nullptr);
  if (!g_status_handle) return;
  g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Report(SERVICE_RUNNING);
  log::Init("svc", false);
  log::Info("服务启动，被控端参数：{}", log::Narrow(g_child_args));

  // 守着用户会话里的被控端：会话切换（换用户登录）或被控端退出了就重新拉起（退出后等 3 秒，防止反复崩溃刷屏）
  HANDLE child = nullptr;
  DWORD child_session = 0xFFFFFFFF;
  ULONGLONG last_spawn = 0;
  for (;;) {
    const DWORD session = WTSGetActiveConsoleSessionId();
    const bool child_dead = child && WaitForSingleObject(child, 0) == WAIT_OBJECT_0;
    if (session != 0xFFFFFFFF && (!child || child_dead || session != child_session) &&
        GetTickCount64() - last_spawn >= 3000) {
      if (child) {
        if (!child_dead) TerminateProcess(child, 0);
        DWORD code = 0;
        GetExitCodeProcess(child, &code);
        if (child_dead) log::Warn("服务：被控端退出了（退出码 {}），重新启动", code);
        CloseHandle(child);
        child = nullptr;
      }
      child = SpawnInSession(session);
      child_session = session;
      last_spawn = GetTickCount64();
    }
    if (WaitForSingleObject(g_stop_event, 1000) == WAIT_OBJECT_0) break;
  }
  if (child) {
    TerminateProcess(child, 0);  // 它的分屏子进程挂在它的作业对象上，一起结束；虚拟屏 1 秒内自动消失
    CloseHandle(child);
  }
  log::Info("服务停止");
  Report(SERVICE_STOPPED);
}

}  // namespace

int RunAsService(const std::wstring& child_args) {
  g_child_args = child_args;
  wchar_t name[64];
  wcscpy_s(name, kServiceName);
  SERVICE_TABLE_ENTRYW table[] = {{name, ServiceMain}, {nullptr, nullptr}};
  return StartServiceCtrlDispatcherW(table) ? 0 : 1;  // 不是被服务管理器启动的（手动双击带 --service）会失败
}

bool IsLocalSystem() {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
  BYTE buf[256];
  DWORD n = 0;
  bool sys = false;
  if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n))
    sys = IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, WinLocalSystemSid) != FALSE;
  CloseHandle(tok);
  return sys;
}

}  // namespace rc::host
