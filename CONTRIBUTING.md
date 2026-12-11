# 参与贡献

谢谢你愿意帮忙！提 Issue、改文档、提代码都欢迎。

## 提 Issue

- **报告问题**：用 Issue 里的「问题报告」模板，写清楚版本（左上角 BlinkDesk 下面那行）、两台电脑的 Windows 版本、怎么连的（局域网 / 哪个组网工具）、操作步骤。
- **日志**：托盘图标右键 →「打开日志文件夹」。日志里有电脑名和网络地址，贴出来之前自己看一下要不要打码。
- **安全问题**不要公开提，见 [SECURITY.md](SECURITY.md)。

## 提代码

1. Fork 本仓库，从 `main` 拉一个分支。
2. 编译和测试都要过（见 README「从源码编译」）：
   ```powershell
   scripts\build.cmd
   build\release\bin\rc-tests.exe
   ```
   编译开着 `/W4`，请不要新增警告。
3. 改了线上格式（`protocol/rc_wire.h`）的，同时改 [docs/protocol.md](docs/protocol.md)，并把 `common/version.h` 的 `kInternalBuild` 加 1（新旧版本靠它判断兼容）。
4. 改了用户能看到的行为，顺手更新 [docs/使用说明.md](docs/使用说明.md) 和 [CHANGELOG.md](CHANGELOG.md) 的「未发布」一节。
5. 提 Pull Request，说明改了什么、怎么测的。

## 代码风格

- C++20，MSVC。缩进 2 个空格，一行不超过 120 个字符左右。
- 界面文字用中文、要短；弹窗统一用 `rc::ui::Dialog`。
- 注释写「为什么这样做」，不写改动历史（历史看 Git）。
- 不引入新的第三方依赖前先开 Issue 讨论；新依赖要写进 `THIRD_PARTY_NOTICES.md`。

## 许可

提交的代码按本仓库的 [MIT License](LICENSE) 发布。
