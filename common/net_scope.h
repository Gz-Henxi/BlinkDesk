#pragma once
// 本机网卡的网段，以及「组网工具」网卡上能去问的地址（内部版本 51）
// Tailscale 之外的组网工具（ZeroTier、蒲公英、EasyTier、Radmin VPN、Hamachi……）也是在本机装一块虚拟网卡，
// 对方的地址就在这块网卡的网段里。被控端据此判断「来的是不是同一个网络里的人」，控制端据此按设备码去找对方。
#include <cstdint>
#include <string>
#include <vector>

namespace rc::net {

struct LocalNet {
  uint32_t addr_be = 0;  // 本机在这块网卡上的地址（网络字节序）
  int prefix = 0;        // 网段长度，比如 24
  bool has_gateway = false;  // 有默认网关的一般是真网卡（家里的路由器）；组网工具的虚拟网卡一般没有
  std::wstring adapter;  // 网卡名
};

// 本机所有开着的 IPv4 网卡（不含本机回环、169.254 自动地址）
std::vector<LocalNet> LocalNets();

// addr 是不是在本机某块网卡的网段里（网段太大的 < /8 不算）
bool OnLocalSubnet(uint32_t addr_be, const std::vector<LocalNet>& nets);

// 没有网关的网卡（组网工具）里，网段不大于 /22 的，把每个地址都列出来（不含自己、网络号、广播），最多 cap 个。
// 有的组网工具不转发广播（EasyTier、WireGuard 一类），按设备码找对方只能挨个问
std::vector<uint32_t> SweepTargets(const std::vector<LocalNet>& nets, size_t cap);

// 系统邻居表里最近打过交道的地址（只取没有网关的网卡上的）。网段太大挨个问不过来时（Radmin 是 /8），靠它补
std::vector<uint32_t> NeighborAddrs(const std::vector<LocalNet>& nets);

}  // namespace rc::net
