// 远程画面顶部工具条。
// 会话窗口负责布局、显示/隐藏和点击；渲染器只按这里的数据画出来。
#pragma once
#include <windows.h>

#include <string>
#include <vector>

namespace rc::client {

// 改成整条标签栏——左边每块屏一个标签，右边是按钮。窗口模式下常驻在画面上方（不挡画面），
// 全屏时鼠标移到最上沿才出现、盖在画面上
// 窗口模式下这条就是窗口的标题栏（像 Edge），最右边是自绘的 最小化 / 最大化 / 关闭
// 标签可拖出成单独窗口、拖回合并；标签后面「+」= 让被控端新加一块虚拟屏
// 加「隐私屏：开 / 关」（在「游戏模式」左边）
// 去掉「画面：适应窗口 / 原始大小」（一直适应窗口），那个位置换成「声音」：点开调音量 / 静音，滚轮也能调
enum class ToolId { Screen, Tab, Sound, Privacy, GameMode, Stats, Fullscreen, Disconnect, Minimize, Maximize, CloseWin, AddScreen };

struct ToolbarItem {
  ToolId id = ToolId::Screen;
  RECT r{};              // 窗口客户区像素
  std::wstring text;
  bool on = false;       // 选中态（青色高亮）
  bool danger = false;   // 红字（断开）
  bool hover = false;
  bool clickable = true;
  int tab = -1;          // ToolId::Tab：第几块屏（0 起）
  bool icon = false;     // text 是 Segoe MDL2 Assets 图标字（标题栏按钮：贴边、方角）
  // 标签上的 ×（多于一个标签时才有），点了关掉这块屏
  bool has_close = false;
  bool close_hover = false;
  RECT close_r{};
};

// 全屏时不再「鼠标碰到最上沿就弹出」——用户用的 MyDockFinder 顶栏就在最上面，老是误触。
// 改成顶部正中一个小把手：鼠标在把手上停一下（或点一下）才展开；离开后很快收起；Ctrl+Alt+T 也能开关
struct Toolbar {
  bool visible = false;
  bool docked = false;   // 常驻（窗口模式）：画面让出这条的高度；否则盖在画面上
  bool handle = false;   // 全屏且标签栏收起时：画顶部正中的小把手
  bool handle_hover = false;
  RECT handle_r{};       // 把手本身（画出来的那一小条）
  RECT bar{};
  std::vector<ToolbarItem> items;
};

}  // namespace rc::client
