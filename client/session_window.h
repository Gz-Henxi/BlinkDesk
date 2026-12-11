// 控制端会话窗口（M1 纯 Win32，M4 起嵌进 Qt 外壳）与输入采集（FR-301 控制端侧）。
#pragma once
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "client/toolbar.h"
#include "protocol/rc_wire.h"

namespace rc::client {

constexpr UINT kMsgSetTitle = WM_APP + 10;  // lParam = new std::wstring*（窗口线程负责 delete）
constexpr UINT kMsgFitVideo = WM_APP + 11;  // wParam = 画面宽，lParam = 画面高：把窗口调成 1:1 显示
constexpr UINT kMsgHostCursor = WM_APP + 12;  // wParam = 1 被控端光标被抓住（游戏）/ 0 已释放
constexpr UINT kMsgCursorShape = WM_APP + 14;  // wParam = wire::CursorKind：被控端当前光标形状
constexpr UINT kMsgGroupClose = WM_APP + 15;  // 同一次连接的其他屏窗口要关了：自己也关（不再转告）
constexpr UINT kMsgHostScreen = WM_APP + 13;  // lParam = new RECT*：这一路在被控端虚拟桌面上的位置（窗口线程 delete）
constexpr UINT kMsgDisconnectAll = WM_APP + 22;  // 断开整个连接：关掉这次连接的所有窗口
constexpr UINT kMsgAddScreenFailed = WM_APP + 24;  // wParam = wire::AddScreenStatus（255 = 对方没回应）：弹窗说明
constexpr UINT kMsgShowDialog = WM_APP + 31;  // wParam = rc::ui::Tone，lParam = new DialogText*（窗口线程 delete）：别的线程要弹窗时用
// wParam = 1 开 / 0 关：隐私屏开关变了，这次连接的所有窗口一起更新按钮（第 1 块屏的进程据此告诉被控端）
constexpr UINT kMsgPrivacyState = WM_APP + 32;
struct DialogText {
  std::wstring title, body;
};

struct SessionCallbacks {
  std::function<void(const wire::InputMsg&)> send_input;
  std::function<RECT()> video_rect;  // 画面在客户区里的矩形
  std::function<void()> on_measure;  // Ctrl+Alt+M
  std::function<void()> on_toggle_overlay;  // Ctrl+Alt+S：参数浮层开关
  std::function<void(const Toolbar&)> set_toolbar;  // 顶部工具条交给渲染器去画
  std::wstring screen_label = L"屏幕 1";  // 工具条最左边显示的这一路是哪块屏
  bool input_enabled = true;
  // 标签页：一次连接的每块屏各是一个进程、一个窗口，同一时间只显示一个；
  // 点标签 = 把位置、大小、全屏状态交给那块屏的窗口，自己藏起来并暂停这一路画面
  int screen_index = 0, screen_count = 1;
  DWORD group = 0;                         // 同一次连接的标识（第 1 块屏那个进程的 PID）
  std::function<void(bool)> on_shown;      // true：本窗口显示了（恢复这一路）；false：藏起来了（暂停）
  // 标签可以拖出成单独窗口（自成一个「窗口组」）、拖回去合并；「+」新加虚拟屏
  DWORD dock = 0;          // 一开始放进哪个窗口组（0 = 主窗口那组）
  int virtual_no = 0;      // 第几块「+」加的虚拟屏（物理屏为 0），标签上显示「虚拟屏 N」
  bool take_over = false;  // 窗口建好后马上接替这个窗口组当前显示的标签（「+」加出来的新屏）
  // 只有第 1 块屏的进程设置：别的窗口点了「+」也转到它这里，由它请被控端加屏、再起新的控制端进程
  std::function<void(DWORD dock, int w, int h, int hz)> on_add_screen;
  std::function<void(DWORD dock, int k)> on_reopen_screen;  // 重新起关掉的第 k 块实体屏，并进 dock 窗口组
  // 声音音量 / 静音变了（任何一个窗口点的都会广播到这次连接的所有窗口）。只有第 1 块屏的进程放声音
  std::function<void(int volume, bool muted, bool host_mute)> on_audio;  // host_mute = 对方电脑不出声
  // 隐私屏开关变了（任何一个窗口点的都会广播）。只有第 1 块屏的进程设置，由它告诉被控端
  std::function<void(bool on)> on_privacy;
  // 画面显示方式：fit = 适应窗口（等比缩放），否则原始大小（1 像素对 1 像素，画面比窗口大时跟着鼠标平移）
  std::function<void(bool fit, float pan_x, float pan_y)> set_view;
  // 把文件 / 文件夹拖进了窗口。nx/ny = 落点在画面里的位置（0..65535）
  std::function<void(std::vector<std::wstring> paths, int32_t nx, int32_t ny)> on_drop_files;
  // 按住左键从画面里拖到了远程窗口外面：问被控端拖的是不是文件。press = 这一下的编号
  std::function<void(uint32_t press)> on_drag_out;
  // 画面上的文件传输界面。pt 是客户区坐标；click = 左键点下去了
  // 返回 0 = 不在上面，1 = 在侧边栏上（箭头光标），2 = 在侧边栏的按钮上（手形）；非 0 时这一下不发给对方
  std::function<int(POINT pt, bool click)> overlay_button;
};

// 声音设置，存在 settings.ini [audio]（volume 0～100，muted 0/1），换版本也记得
void LoadAudioSettings(int* volume, bool* muted, bool* host_mute = nullptr);
// 第 1 块屏的进程收到被控端屏幕表后调用：哪几路是实体屏（位掩码），「+」菜单按它列关掉的屏
void SetHostPhysicalScreens(HWND main, uint32_t mask);
// 任意线程：把隐私屏开关设成 on，广播给这次连接的所有窗口（对方不支持 / 失败时网络线程用来关回去）
void SetPrivacy(HWND any, bool on);

HWND CreateSessionWindow(const std::wstring& title, int w, int h, SessionCallbacks* cb, bool visible = true);
// 标签栏常驻时占的高度（像素，窗口模式；全屏时为 0）
int DockedBarHeight(HWND h);
void ToggleFullscreen(HWND hwnd);
// 当前是否在游戏模式（相对鼠标：本机光标隐藏并锁在窗口内，发原始位移）
bool RelativeMouseActive();
// 渲染线程每画好一帧新画面调用：切标签时等新画面画好才露面，切换不闪黑
void NotifyFramePresented();
// 跑消息循环直到窗口关闭
void RunMessageLoop();

}  // namespace rc::client
