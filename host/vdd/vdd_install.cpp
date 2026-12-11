// 虚拟屏驱动自动安装。
// 不用用户另外装驱动。Parsec 驱动的再分发条款没查到，所以不把安装包塞进我们的发布包，
// 而是被控端（管理员 / 系统服务）第一次需要时自己从 Parsec 官方地址下载、校验数字签名、静默安装（/S）。
// 顺序：程序目录 drivers\ 下有安装包就用（离线时用户可以手动放）→ 之前下载过的缓存 → 官网下载。
#include "host/vdd/vdd_install.h"

#include "common/version.h"

#include <shlobj.h>
#include <softpub.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <wintrust.h>

#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

#include "common/log.h"

namespace rc::host {

namespace {

constexpr wchar_t kHost[] = L"builds.parsec.app";
constexpr wchar_t kPath[] = L"/vdd/parsec-vdd-0.41.0.0.exe";
constexpr wchar_t kFile[] = L"parsec-vdd-0.41.0.0.exe";

std::filesystem::path ExeDir() {
  wchar_t p[MAX_PATH];
  GetModuleFileNameW(nullptr, p, MAX_PATH);
  return std::filesystem::path(p).parent_path();
}

std::filesystem::path CacheDir() {
  PWSTR pd = nullptr;
  std::filesystem::path dir = L"C:\\ProgramData";
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &pd))) dir = pd;
  CoTaskMemFree(pd);
  return dir / L"RemoteControl" / L"drivers";
}

bool IsAdmin() {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
  TOKEN_ELEVATION e{};
  DWORD n = 0;
  const bool ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
  CloseHandle(tok);
  return ok;
}

// 文件的 Authenticode 签名有效（证书链到受信任的根）。返回签名者名字（日志用）
bool SignatureValid(const std::filesystem::path& file, std::wstring* signer) {
  WINTRUST_FILE_INFO fi{sizeof(fi)};
  fi.pcwszFilePath = file.c_str();
  WINTRUST_DATA wd{sizeof(wd)};
  wd.dwUIChoice = WTD_UI_NONE;
  wd.fdwRevocationChecks = WTD_REVOKE_NONE;
  wd.dwUnionChoice = WTD_CHOICE_FILE;
  wd.pFile = &fi;
  wd.dwStateAction = WTD_STATEACTION_VERIFY;
  GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  const LONG r = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wd);
  wd.dwStateAction = WTD_STATEACTION_CLOSE;
  WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wd);
  if (r != ERROR_SUCCESS) {
    log::Error("虚拟屏驱动安装包签名校验没通过（0x{:08X}），不安装", static_cast<uint32_t>(r));
    return false;
  }
  // 取签名者名字
  HCERTSTORE store = nullptr;
  HCRYPTMSG msg = nullptr;
  if (CryptQueryObject(CERT_QUERY_OBJECT_FILE, file.c_str(), CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
                       CERT_QUERY_FORMAT_FLAG_BINARY, 0, nullptr, nullptr, nullptr, &store, &msg, nullptr)) {
    DWORD n = 0;
    if (CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &n)) {
      std::vector<uint8_t> b(n);
      if (CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, b.data(), &n)) {
        auto* si = reinterpret_cast<CMSG_SIGNER_INFO*>(b.data());
        CERT_INFO ci{};
        ci.Issuer = si->Issuer;
        ci.SerialNumber = si->SerialNumber;
        if (PCCERT_CONTEXT c = CertFindCertificateInStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0,
                                                          CERT_FIND_SUBJECT_CERT, &ci, nullptr)) {
          wchar_t name[256] = L"";
          CertGetNameStringW(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 256);
          *signer = name;
          CertFreeCertificateContext(c);
        }
      }
    }
  }
  if (msg) CryptMsgClose(msg);
  if (store) CertCloseStore(store, 0);
  return true;
}

// 从 Parsec 官网下载到 dst（先写 .part，完整了再改名）
bool Download(const std::filesystem::path& dst) {
  bool ok = false;
  HINTERNET s = WinHttpOpen((std::wstring(L"BlinkDesk/") + rc::kVersionText).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
  if (!s) s = WinHttpOpen((std::wstring(L"BlinkDesk/") + rc::kVersionText).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
  if (!s) return false;
  WinHttpSetTimeouts(s, 10000, 10000, 20000, 30000);
  HINTERNET c = WinHttpConnect(s, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
  HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", kPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       WINHTTP_FLAG_SECURE)
                  : nullptr;
  if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(r, nullptr)) {
    DWORD status = 0, sz = sizeof(status);
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                        &sz, WINHTTP_NO_HEADER_INDEX);
    if (status == 200) {
      const auto part = std::filesystem::path(dst).concat(L".part");
      std::ofstream out(part, std::ios::binary | std::ios::trunc);
      std::vector<char> buf(64 * 1024);
      uint64_t total = 0;
      DWORD got = 0;
      bool read_ok = true;
      for (;;) {
        if (!WinHttpReadData(r, buf.data(), static_cast<DWORD>(buf.size()), &got)) {
          read_ok = false;
          break;
        }
        if (got == 0) break;
        out.write(buf.data(), got);
        total += got;
      }
      out.close();
      std::error_code ec;
      if (read_ok && total > 100 * 1024) {
        std::filesystem::rename(part, dst, ec);
        ok = !ec;
      } else {
        std::filesystem::remove(part, ec);
      }
      log::Info("虚拟屏驱动安装包下载{}（{} KB）", ok ? "完成" : "失败", total / 1024);
    } else {
      log::Error("虚拟屏驱动下载失败：服务器返回 {}", status);
    }
  } else {
    log::Error("虚拟屏驱动下载失败：连不上 {}（错误 {}）。没网时可以把 {} 放到程序目录的 drivers 文件夹里", log::Narrow(kHost),
               GetLastError(), log::Narrow(kFile));
  }
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
  WinHttpCloseHandle(s);
  return ok;
}

std::mutex g_mu;
int g_result = -1;  // -1 还没试过；0 失败；1 装好了（同一个进程只自动装一次，失败了不反复下载）

}  // namespace

bool InstallParsecVdd() {
  std::lock_guard lk(g_mu);
  if (g_result >= 0) return g_result == 1;
  g_result = 0;
  if (!IsAdmin()) {
    log::Error("虚拟屏驱动没装，被控端也不是管理员权限，装不了。请在被控页勾「以管理员身份运行」");
    return false;
  }
  std::error_code ec;
  std::filesystem::path pkg = ExeDir() / L"drivers" / kFile;
  if (!std::filesystem::exists(pkg, ec)) {
    std::filesystem::create_directories(CacheDir(), ec);
    pkg = CacheDir() / kFile;
    if (!std::filesystem::exists(pkg, ec)) {
      log::Info("虚拟屏驱动没装：从 Parsec 官网下载安装包（约 1 MB）");
      if (!Download(pkg)) return false;
    }
  }
  std::wstring signer;
  if (!SignatureValid(pkg, &signer)) {
    std::filesystem::remove(pkg, ec);  // 坏的缓存删掉，下次重新下
    return false;
  }
  log::Info("虚拟屏驱动安装包签名有效（签名者：{}），静默安装中…", log::Narrow(signer));
  std::wstring cmd = L"\"" + pkg.wstring() + L"\" /S";
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(pkg.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      pkg.parent_path().c_str(), &si, &pi)) {
    log::Error("虚拟屏驱动安装程序启动失败 {}", GetLastError());
    return false;
  }
  const DWORD w = WaitForSingleObject(pi.hProcess, 180'000);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  if (w != WAIT_OBJECT_0) {
    log::Error("虚拟屏驱动安装 3 分钟没结束，放弃");
    return false;
  }
  log::Info("虚拟屏驱动安装程序结束（退出码 {}）", code);
  g_result = 1;  // 装没装上由调用方重新打开设备来判断
  return true;
}

}  // namespace rc::host
