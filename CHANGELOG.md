# 更新记录

格式参考 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，版本号按 [语义化版本](https://semver.org/lang/zh-CN/)。

## [未发布]

## [1.0.1] - 2026-12-11

### 修复
- 从发布页下载的包（不带 OpenH264）点「开始被控」会提示「后台服务没装上」：装后台服务时不再要求有 OpenH264 的 DLL。
- 被控端没有 NVIDIA 显卡、又没放 OpenH264 时，控制端以前只看到黑屏；现在控制端弹「对方电脑出不了画面」，被控那台开始被控时也会提醒。
- 后来才放进程序文件夹的 OpenH264 DLL，会在下次开始被控时带进后台服务。

### 文档
- 新增英文 README（README.en.md），中英文可以互相切换。
- 使用说明里的按钮和弹窗文字改成和程序一致；补充 OpenH264 下载步骤、Windows「已保护你的电脑」提示的处理。

## [1.0.0] - 2026-12-11

第一个公开版本。

### 功能
- 点对点远程桌面：局域网或任意组网工具（Tailscale、ZeroTier、EasyTier、Radmin VPN、蒲公英等）里直接连，不需要服务器和账号。
- 9 位设备码 + 连接密码；最近连接和全部连接记录，显示对方在不在线。
- NVENC 硬件编码 / OpenH264 软件编码，Media Foundation 硬件解码，码率自适应。
- 多屏标签，可拖成单独窗口；给对方新加虚拟屏。
- 游戏模式（相对鼠标、锁光标）。
- 远程声音（无损），可让对方电脑静音。
- 剪贴板同步（文字、图片、文件）；文件拖进远程窗口、从远程窗口拖到本机文件夹。
- 隐私屏；被控端侧边栏可随时断开。
- 系统服务方式被控、开机自动启动、可操作登录界面。
- 自定义快捷键。
- CPace 密码握手 + 逐包加密，输错锁定；可选只接受局域网（`only_local=1`）。

[未发布]: https://github.com/Gz-Henxi/BlinkDesk/compare/v1.0.1...HEAD
[1.0.1]: https://github.com/Gz-Henxi/BlinkDesk/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/Gz-Henxi/BlinkDesk/releases/tag/v1.0.0
