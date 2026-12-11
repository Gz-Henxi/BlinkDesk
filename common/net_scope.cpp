#include "common/net_scope.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>

#include <algorithm>

namespace rc::net {

std::vector<LocalNet> LocalNets() {
  std::vector<LocalNet> out;
  ULONG len = 16 * 1024;
  std::vector<uint8_t> buf(len);
  auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  constexpr ULONG kFlags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
  ULONG r = GetAdaptersAddresses(AF_INET, kFlags, nullptr, aa, &len);
  if (r == ERROR_BUFFER_OVERFLOW) {
    buf.resize(len);
    aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    r = GetAdaptersAddresses(AF_INET, kFlags, nullptr, aa, &len);
  }
  if (r != NO_ERROR) return out;
  for (auto* a = aa; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
      const uint8_t* b = reinterpret_cast<const uint8_t*>(&sin->sin_addr);
      if (b[0] == 127 || (b[0] == 169 && b[1] == 254)) continue;
      LocalNet n;
      n.addr_be = sin->sin_addr.s_addr;
      n.prefix = u->OnLinkPrefixLength;
      n.has_gateway = a->FirstGatewayAddress != nullptr;
      n.adapter = a->FriendlyName ? a->FriendlyName : L"";
      out.push_back(std::move(n));
    }
  }
  return out;
}

static uint32_t Mask(int prefix) { return prefix <= 0 ? 0 : prefix >= 32 ? ~0u : ~0u << (32 - prefix); }

bool OnLocalSubnet(uint32_t addr_be, const std::vector<LocalNet>& nets) {
  const uint32_t a = ntohl(addr_be);
  for (const auto& n : nets) {
    if (n.prefix < 8 || n.prefix > 32) continue;
    const uint32_t m = Mask(n.prefix);
    if ((a & m) == (ntohl(n.addr_be) & m)) return true;
  }
  return false;
}

std::vector<uint32_t> SweepTargets(const std::vector<LocalNet>& nets, size_t cap) {
  std::vector<uint32_t> out;
  for (const auto& n : nets) {
    if (n.has_gateway || n.prefix < 22 || n.prefix > 30) continue;
    const uint32_t m = Mask(n.prefix), self = ntohl(n.addr_be), base = self & m, last = base | ~m;
    for (uint32_t h = base + 1; h < last && out.size() < cap; ++h)
      if (h != self) out.push_back(htonl(h));
  }
  return out;
}

std::vector<uint32_t> NeighborAddrs(const std::vector<LocalNet>& nets) {
  std::vector<uint32_t> out;
  std::vector<LocalNet> vpn;
  for (const auto& n : nets)
    if (!n.has_gateway) vpn.push_back(n);
  if (vpn.empty()) return out;
  MIB_IPNET_TABLE2* t = nullptr;
  if (GetIpNetTable2(AF_INET, &t) != NO_ERROR || !t) return out;
  for (ULONG i = 0; i < t->NumEntries; ++i) {
    const auto& e = t->Table[i];
    if (e.State == NlnsUnreachable || e.State == NlnsIncomplete) continue;
    const uint32_t a = e.Address.Ipv4.sin_addr.s_addr, h = ntohl(a);
    if ((h >> 28) == 0xE || h == 0xFFFFFFFF) continue;  // 组播、广播
    for (const auto& n : vpn) {
      const uint32_t m = Mask(n.prefix);
      if (n.prefix >= 8 && (h & m) == (ntohl(n.addr_be) & m) && h != ntohl(n.addr_be) && (h & ~m) != ~m) {
        out.push_back(a);
        break;
      }
    }
  }
  FreeMibTable(t);
  return out;
}

}  // namespace rc::net
