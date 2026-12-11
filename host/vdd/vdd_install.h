// 虚拟屏驱动（Parsec VDD 0.41）自动安装。需要管理员 / 系统服务权限。
#pragma once

namespace rc::host {

// 下载（或用程序目录 drivers\ 里的）官方安装包 → 校验数字签名 → 静默安装。
// 同一进程只试一次；返回 true 表示安装程序跑完了（装没装上要再 Open 一次驱动看）
bool InstallParsecVdd();

}  // namespace rc::host
