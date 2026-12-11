// 设备码 + 连接密码。
// 设备码：9 位数字，每台电脑一个，固定不变；连接密码：6 位（数字 + 小写字母，去掉易混的 0 o 1 l i），点「修改」才变。
// 两者存在 %ProgramData%\RemoteControl\host.ini：界面（普通 / 管理员）、被控端（含系统服务 SYSTEM 身份）都读同一份。
// 认证：被控端发随机数（AuthChallenge），控制端回 HMAC-SHA256(key, 随机数)，key = SHA256("rc-auth-v1:<设备码>:<密码>")。
// 密码本身不上网络；随机数一次一用，防重放。画面和输入目前仍未加密。
#pragma once
#include <array>
#include <cstdint>
#include <string>

namespace rc::auth {

using Key = std::array<uint8_t, 32>;
using Nonce = std::array<uint8_t, 16>;

struct DeviceCreds {
  uint32_t id = 0;        // 100000000 ~ 999999999
  std::wstring password;  // 小写
};

std::wstring ConfigDir();  // %ProgramData%\RemoteControl（不存在就建，交互用户和 SYSTEM、管理员都能读写）
bool LoadCreds(DeviceCreds* c);
bool SaveCreds(const DeviceCreds& c);
// 读不到就新建一份并保存。saved=false 表示保存失败（只在本进程内有效）
DeviceCreds LoadOrCreateCreds(bool* saved = nullptr);

uint32_t NewDeviceId();
std::wstring NewPassword();
std::wstring FormatId(uint32_t id);                     // "123 456 789"
bool ParseId(const std::wstring& s, uint32_t* id);      // 9 位数字，可带空格、短横线
std::wstring NormalizePassword(const std::wstring& s);  // 去空格、转小写

void RandomBytes(void* p, size_t n);
Key DeriveKey(uint32_t id, const std::wstring& password);
Key Proof(const Key& key, const Nonce& nonce);  // HMAC-SHA256(key, nonce)
Key HmacSha256(const void* key, size_t key_len, const void* data, size_t len);
bool Equal(const Key& a, const Key& b);  // 常数时间比较

}  // namespace rc::auth
