#include "common/device_auth.h"

#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shlobj.h>

#include <cwctype>

namespace rc::auth {

namespace {

std::string Utf8(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

std::wstring IniPath() { return ConfigDir() + L"\\host.ini"; }

// 统一的哈希入口：hmac_key 为空时算 SHA256，否则 HMAC-SHA256
Key Hash(const void* hmac_key, size_t key_len, const void* data, size_t len) {
  Key out{};
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE h = nullptr;
  const ULONG flags = hmac_key ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, flags) == 0) {
    if (BCryptCreateHash(alg, &h, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(hmac_key)),
                         static_cast<ULONG>(key_len), 0) == 0) {
      BCryptHashData(h, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(len), 0);
      BCryptFinishHash(h, out.data(), static_cast<ULONG>(out.size()), 0);
      BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
  }
  return out;
}

}  // namespace

std::wstring ConfigDir() {
  wchar_t* pd = nullptr;
  std::wstring dir = L"C:\\ProgramData";
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &pd))) dir = pd;
  CoTaskMemFree(pd);
  dir += L"\\RemoteControl";
  if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) {
    // 新建时就定好权限：SYSTEM、管理员、当前登录（交互）用户都能读写，其他人（网络登录、服务账户）不能
    SECURITY_ATTRIBUTES sa{sizeof(sa)};
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;IU)",
                                                             SDDL_REVISION_1, &sd, nullptr)) {
      sa.lpSecurityDescriptor = sd;
      CreateDirectoryW(dir.c_str(), &sa);
      LocalFree(sd);
    } else {
      CreateDirectoryW(dir.c_str(), nullptr);
    }
  }
  return dir;
}

bool LoadCreds(DeviceCreds* c) {
  wchar_t buf[64];
  const std::wstring ini = IniPath();
  GetPrivateProfileStringW(L"device", L"id", L"", buf, 64, ini.c_str());
  uint32_t id = 0;
  if (!ParseId(buf, &id)) return false;
  GetPrivateProfileStringW(L"device", L"password", L"", buf, 64, ini.c_str());
  std::wstring pw = NormalizePassword(buf);
  if (pw.size() < 4) return false;
  c->id = id;
  c->password = pw;
  return true;
}

bool SaveCreds(const DeviceCreds& c) {
  const std::wstring ini = IniPath();
  return WritePrivateProfileStringW(L"device", L"id", std::to_wstring(c.id).c_str(), ini.c_str()) &&
         WritePrivateProfileStringW(L"device", L"password", c.password.c_str(), ini.c_str());
}

DeviceCreds LoadOrCreateCreds(bool* saved) {
  DeviceCreds c;
  if (LoadCreds(&c)) {
    if (saved) *saved = true;
    return c;
  }
  c.id = NewDeviceId();
  c.password = NewPassword();
  const bool ok = SaveCreds(c);
  if (saved) *saved = ok;
  return c;
}

void RandomBytes(void* p, size_t n) {
  BCryptGenRandom(nullptr, static_cast<PUCHAR>(p), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

uint32_t NewDeviceId() {
  uint32_t r = 0;
  RandomBytes(&r, sizeof(r));
  return 100'000'000u + r % 900'000'000u;
}

std::wstring NewPassword() {
  static const wchar_t kChars[] = L"23456789abcdefghjkmnpqrstuvwxyz";  // 去掉 0 o 1 l i
  constexpr size_t kN = sizeof(kChars) / sizeof(kChars[0]) - 1;
  // 8 位，保证既有字母又有数字（和自定义密码的规则一样，用户）
  for (;;) {
    uint8_t r[8];
    RandomBytes(r, sizeof(r));
    std::wstring s;
    bool digit = false, letter = false;
    for (uint8_t b : r) {
      const wchar_t c = kChars[b % kN];
      s += c;
      (c <= L'9' ? digit : letter) = true;
    }
    if (digit && letter) return s;
  }
}

std::wstring FormatId(uint32_t id) {
  std::wstring s = std::to_wstring(id);
  if (s.size() != 9) return s;
  return s.substr(0, 3) + L" " + s.substr(3, 3) + L" " + s.substr(6, 3);
}

bool ParseId(const std::wstring& s, uint32_t* id) {
  std::wstring d;
  for (wchar_t c : s) {
    if (c == L' ' || c == L'-' || c == L'\t' || c == 0x3000) continue;
    if (c < L'0' || c > L'9') return false;
    d += c;
  }
  if (d.size() != 9 || d[0] == L'0') return false;
  *id = static_cast<uint32_t>(std::stoul(d));
  return true;
}

std::wstring NormalizePassword(const std::wstring& s) {
  std::wstring o;
  for (wchar_t c : s)
    if (!std::iswspace(c) && c != 0x3000) o += static_cast<wchar_t>(std::towlower(c));
  return o;
}

Key HmacSha256(const void* key, size_t key_len, const void* data, size_t len) {
  static const uint8_t kEmpty = 0;
  return Hash(key_len ? key : &kEmpty, key_len, data, len);
}

Key DeriveKey(uint32_t id, const std::wstring& password) {
  const std::string s = "rc-auth-v1:" + std::to_string(id) + ":" + Utf8(NormalizePassword(password));
  return Hash(nullptr, 0, s.data(), s.size());
}

Key Proof(const Key& key, const Nonce& nonce) { return HmacSha256(key.data(), key.size(), nonce.data(), nonce.size()); }

bool Equal(const Key& a, const Key& b) {
  uint8_t d = 0;
  for (size_t i = 0; i < a.size(); ++i) d |= a[i] ^ b[i];
  return d == 0;
}

}  // namespace rc::auth
