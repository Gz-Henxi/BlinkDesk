#pragma once
#include <cstdint>

namespace rc::host {

// 检查 Windows 防火墙是否放行本程序的入站 UDP，结果写进日志并显示在控制台（只读，不改任何设置）
void CheckFirewall(uint16_t port);

}  // namespace rc::host
