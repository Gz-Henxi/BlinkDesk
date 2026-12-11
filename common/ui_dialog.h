#pragma once
// BlinkDesk 统一弹窗：深色圆角卡片 + 半透明阴影 + 状态图标 + 渐变主按钮，替换系统 MessageBox。
// 用户：系统弹窗「像报错」、括号里一堆说明太多。文案只写一句标题 + 一两句正文。
#include <windows.h>

#include <string_view>

namespace rc::ui {

enum class Tone { Info, Ok, Warn, Error, Ask };

// 模态弹窗：返回 true = 点了主按钮（或按回车），false = 次按钮 / Esc / 关闭。
// owner 可以为空（独立弹出、置顶）。secondary 为空就只有一个按钮。
bool Dialog(HWND owner, Tone tone, std::wstring_view title, std::wstring_view body,
            std::wstring_view primary = L"知道了", std::wstring_view secondary = {});

}  // namespace rc::ui
