#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdint>
#include <string>
#include <vector>

#include "protocol/rc_wire.h"

namespace rc {

struct Endpoint {
  sockaddr_in addr{};
  bool valid = false;
  std::string ToString() const;
  bool operator==(const Endpoint& o) const {
    return valid == o.valid && addr.sin_addr.s_addr == o.addr.sin_addr.s_addr && addr.sin_port == o.addr.sin_port;
  }
  static Endpoint Parse(const std::string& host, uint16_t port);  // 只支持 IPv4 字面量或主机名
};

class UdpSocket {
 public:
  UdpSocket();
  ~UdpSocket();
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;

  bool Bind(uint16_t port);  // port = 0 表示随机端口
  // 线程安全（UDP sendto 本身是原子的）
  bool SendTo(const Endpoint& to, const void* data, size_t len);
  // 阻塞接收，timeout_ms 内无数据返回 0；出错返回 -1
  int RecvFrom(void* buf, size_t cap, Endpoint* from, int timeout_ms);
  void Close();

 private:
  SOCKET s_ = INVALID_SOCKET;
};

// 组包工具：Header + 定长消息 + 可选尾部负载
class PacketWriter {
 public:
  PacketWriter(wire::MsgType type, uint32_t seq, uint64_t ts_us);
  template <class T>
  void Put(const T& v) { Append(&v, sizeof(T)); }
  void Append(const void* p, size_t n);
  const uint8_t* data() const { return buf_.data(); }
  size_t size() const { return buf_.size(); }
  std::vector<uint8_t>& bytes() { return buf_; }

 private:
  std::vector<uint8_t> buf_;
};

bool InitWinsock();

}  // namespace rc
