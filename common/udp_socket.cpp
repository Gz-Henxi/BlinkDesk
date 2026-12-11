#include "common/udp_socket.h"

#include <cstring>
#include <format>

#include "common/log.h"

namespace rc {

bool InitWinsock() {
  static bool ok = [] {
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
  }();
  return ok;
}

std::string Endpoint::ToString() const {
  if (!valid) return "(none)";
  char ip[INET_ADDRSTRLEN] = {};
  inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
  return std::format("{}:{}", ip, ntohs(addr.sin_port));
}

Endpoint Endpoint::Parse(const std::string& host, uint16_t port) {
  InitWinsock();
  Endpoint e;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return e;
  e.addr = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
  e.addr.sin_port = htons(port);
  e.valid = true;
  freeaddrinfo(res);
  return e;
}

UdpSocket::UdpSocket() { InitWinsock(); }
UdpSocket::~UdpSocket() { Close(); }

bool UdpSocket::Bind(uint16_t port) {
  s_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s_ == INVALID_SOCKET) return false;
  // 1080p 的 I 帧可能有几百个分片，收发缓冲要够大
  int buf = 8 * 1024 * 1024;
  setsockopt(s_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&buf), sizeof(buf));
  setsockopt(s_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&buf), sizeof(buf));
  // 关掉「对端端口不可达导致 recvfrom 返回 WSAECONNRESET」的行为
  BOOL off = FALSE;
  DWORD ret = 0;
  WSAIoctl(s_, _WSAIOW(IOC_VENDOR, 12) /*SIO_UDP_CONNRESET*/, &off, sizeof(off), nullptr, 0, &ret, nullptr, nullptr);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(port);
  if (bind(s_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
    log::Error("UDP bind {} 失败: {}", port, WSAGetLastError());
    Close();
    return false;
  }
  return true;
}

bool UdpSocket::SendTo(const Endpoint& to, const void* data, size_t len) {
  if (s_ == INVALID_SOCKET || !to.valid) return false;
  int n = sendto(s_, static_cast<const char*>(data), static_cast<int>(len), 0,
                 reinterpret_cast<const sockaddr*>(&to.addr), sizeof(to.addr));
  return n == static_cast<int>(len);
}

int UdpSocket::RecvFrom(void* buf, size_t cap, Endpoint* from, int timeout_ms) {
  if (s_ == INVALID_SOCKET) return -1;
  WSAPOLLFD pfd{s_, POLLRDNORM, 0};
  int r = WSAPoll(&pfd, 1, timeout_ms);
  if (r == 0) return 0;
  if (r < 0) return -1;
  sockaddr_in a{};
  int alen = sizeof(a);
  int n = recvfrom(s_, static_cast<char*>(buf), static_cast<int>(cap), 0, reinterpret_cast<sockaddr*>(&a), &alen);
  if (n < 0) {
    int e = WSAGetLastError();
    if (e == WSAEMSGSIZE || e == WSAECONNRESET) return 0;  // 超长包或 ICMP 噪声，忽略
    return -1;
  }
  if (from) {
    from->addr = a;
    from->valid = true;
  }
  return n;
}

void UdpSocket::Close() {
  if (s_ != INVALID_SOCKET) {
    closesocket(s_);
    s_ = INVALID_SOCKET;
  }
}

PacketWriter::PacketWriter(wire::MsgType type, uint32_t seq, uint64_t ts_us) {
  buf_.reserve(wire::kMaxDatagram);
  wire::Header h{wire::kMagic, wire::kVersion, type, 0, seq, ts_us};
  Append(&h, sizeof(h));
}

void PacketWriter::Append(const void* p, size_t n) {
  auto* b = static_cast<const uint8_t*>(p);
  buf_.insert(buf_.end(), b, b + n);
}

}  // namespace rc
