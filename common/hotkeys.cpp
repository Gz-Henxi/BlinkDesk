#include "common/hotkeys.h"

#include <shlobj.h>

#include <format>

namespace rc::hotkeys {

namespace {
struct Spec {
  const wchar_t* key;
  const wchar_t* label;
  Combo def;
};
// 默认值沿用的 Ctrl+Alt+键（用户 要求去掉 Shift）
constexpr Spec kSpecs[kCount] = {
    {L"switch", L"切到第 1～8 块屏", {kCtrl | kAlt, 0}},
    {L"fullscreen", L"全屏 / 退出全屏", {kCtrl | kAlt, 'F'}},
    {L"toolbar", L"全屏时展开 / 收起标签栏", {kCtrl | kAlt, 'T'}},
    {L"close_screen", L"关掉正在看的这块屏", {kCtrl | kAlt, 'W'}},
    {L"game_mode", L"游戏模式开 / 关", {kCtrl | kAlt, 'G'}},
    {L"stats", L"显示 / 隐藏参数", {kCtrl | kAlt, 'S'}},
    {L"disconnect", L"断开连接", {kCtrl | kAlt, 'Q'}},
};
}  // namespace

const wchar_t* IniKey(Action a) { return kSpecs[static_cast<int>(a)].key; }
const wchar_t* Label(Action a) { return kSpecs[static_cast<int>(a)].label; }
Combo Default(Action a) { return kSpecs[static_cast<int>(a)].def; }

int ModCount(unsigned m) { return !!(m & kCtrl) + !!(m & kAlt) + !!(m & kShift) + !!(m & kWin); }

std::wstring KeyName(unsigned vk) {
  if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::wstring(1, static_cast<wchar_t>(vk));
  if (vk >= VK_F1 && vk <= VK_F24) return std::format(L"F{}", vk - VK_F1 + 1);
  if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return std::format(L"小键盘 {}", vk - VK_NUMPAD0);
  switch (vk) {
    case VK_SPACE: return L"空格";
    case VK_TAB: return L"Tab";
    case VK_RETURN: return L"回车";
    case VK_BACK: return L"退格";
    case VK_INSERT: return L"Insert";
    case VK_DELETE: return L"Delete";
    case VK_HOME: return L"Home";
    case VK_END: return L"End";
    case VK_PRIOR: return L"PgUp";
    case VK_NEXT: return L"PgDn";
    case VK_LEFT: return L"←";
    case VK_RIGHT: return L"→";
    case VK_UP: return L"↑";
    case VK_DOWN: return L"↓";
    case VK_PAUSE: return L"Pause";
    default: break;
  }
  const UINT ch = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0x7FFF;
  if (ch >= 0x21 && ch < 0x7F) return std::wstring(1, static_cast<wchar_t>(ch));
  return std::format(L"键 {}", vk);
}

std::wstring Format(Action a, const Combo& c) {
  std::wstring s;
  if (c.mods & kCtrl) s += L"Ctrl + ";
  if (c.mods & kAlt) s += L"Alt + ";
  if (c.mods & kShift) s += L"Shift + ";
  if (c.mods & kWin) s += L"Win + ";
  s += a == Action::SwitchScreen ? L"1～8" : KeyName(c.vk);
  return s;
}

std::wstring SettingsPath() {
  wchar_t* appdata = nullptr;
  std::wstring dir = L".";
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) dir = appdata;
  CoTaskMemFree(appdata);
  return dir + L"\\RemoteControl\\settings.ini";
}

Table Load() {
  Table t;
  const std::wstring path = SettingsPath();
  for (int i = 0; i < kCount; ++i) {
    const Action a = static_cast<Action>(i);
    t[i] = Default(a);
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"hotkeys", IniKey(a), L"", buf, 64, path.c_str());
    unsigned m = 0, vk = 0;
    if (swscanf_s(buf, L"%u,%u", &m, &vk) == 2 && ModCount(m & 15) >= 2 && (a == Action::SwitchScreen || (vk > 0 && vk < 256)))
      t[i] = {m & 15, a == Action::SwitchScreen ? 0u : vk};
  }
  return t;
}

void Save(Action a, const Combo& c) {
  WritePrivateProfileStringW(L"hotkeys", IniKey(a), std::format(L"{},{}", c.mods, c.vk).c_str(), SettingsPath().c_str());
}

void ResetAll() { WritePrivateProfileStringW(L"hotkeys", nullptr, nullptr, SettingsPath().c_str()); }

}  // namespace rc::hotkeys
