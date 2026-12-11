// 快捷键：界面「快捷键」页查看和修改，控制端每次连接时读。
// 存在 %APPDATA%\RemoteControl\settings.ini 的 [hotkeys] 段，值是「修饰键位,虚拟键码」（例 3,81 = Ctrl+Alt+Q）
#pragma once
#include <windows.h>

#include <array>
#include <string>

namespace rc::hotkeys {

enum Mod : unsigned { kCtrl = 1, kAlt = 2, kShift = 4, kWin = 8 };

enum class Action : int {
  SwitchScreen = 0,  // 修饰键 + 1～8：切到本窗口第几个标签（只改修饰键）
  Fullscreen,
  Toolbar,
  CloseScreen,
  GameMode,
  Stats,
  Disconnect,
  Count
};
constexpr int kCount = static_cast<int>(Action::Count);

struct Combo {
  unsigned mods = 0;
  unsigned vk = 0;  // SwitchScreen 固定为 0（代表数字 1～8）
  bool operator==(const Combo&) const = default;
};
using Table = std::array<Combo, kCount>;

const wchar_t* IniKey(Action a);
const wchar_t* Label(Action a);  // 给人看的名字，如「全屏 / 退出全屏」
Combo Default(Action a);
std::wstring Format(Action a, const Combo& c);  // 「Ctrl + Alt + F」「Ctrl + Alt + 1～8」
std::wstring KeyName(unsigned vk);
int ModCount(unsigned mods);

std::wstring SettingsPath();  // %APPDATA%\RemoteControl\settings.ini
Table Load();
void Save(Action a, const Combo& c);
void ResetAll();

}  // namespace rc::hotkeys
