// 按键 / 鼠标按钮可靠送达。
// 输入走 UDP、只发一遍。传文件时线路被压到会丢一点包（码率控制允许到 15%），丢的要是「松开左键」，
// 被控端的左键就一直按着：别的屏点不动，直到再完整按一次（表现为：传输时别的屏选不中，拖一下窗口又好了）。
// 做法：按键、按钮、滚轮、ReleaseAll 带一个递增序号，控制端立即发 + 10 ms + 40 ms 各补一遍；
// 被控端只执行比上一个大的序号 —— 重复的丢掉，迟到的（后面的已经执行了）也丢掉，不会把「按下」排到「松开」后面。
#pragma once
#include <cstdint>
#include <cstring>

#include "protocol/rc_wire.h"

namespace rc {

inline bool InputNeedsSeq(wire::InputKind k) {
  return k == wire::InputKind::KeyDown || k == wire::InputKind::KeyUp || k == wire::InputKind::MouseButton ||
         k == wire::InputKind::MouseWheel || k == wire::InputKind::ReleaseAll;
}

inline void SetInputSeq(wire::InputMsg* m, uint16_t seq) {
  m->reserved[0] = static_cast<uint8_t>(seq & 0xFF);
  m->reserved[1] = static_cast<uint8_t>(seq >> 8);
  m->reserved[2] = 1;
}

inline bool GetInputSeq(const wire::InputMsg& m, uint16_t* seq) {
  if (!(m.reserved[2] & 1)) return false;
  *seq = static_cast<uint16_t>(m.reserved[0] | (m.reserved[1] << 8));
  return true;
}

// 被控端：每个连接一个。不带序号的（旧控制端、鼠标移动）照常执行
class InputSeqFilter {
 public:
  void Reset() { have_ = false; }
  bool Accept(const wire::InputMsg& m) {
    uint16_t s;
    if (!GetInputSeq(m, &s)) return true;
    if (have_ && static_cast<int16_t>(static_cast<uint16_t>(s - last_)) <= 0) return false;
    have_ = true;
    last_ = s;
    return true;
  }

 private:
  bool have_ = false;
  uint16_t last_ = 0;
};

}  // namespace rc
