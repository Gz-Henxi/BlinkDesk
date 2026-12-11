// 远程声音的编码：48 kHz 双声道 16 位 PCM 的无损压缩。
// 做法同 FLAC 的思路、简化版：左右声道换成「中 / 侧」，每声道在 0～2 阶固定预测里挑残差最小的，
// 残差用 Rice 码。每包（10 ms）独立可解，丢一包不影响下一包；没有算法延迟。
// 压完不比原始小（噪声类声音）就原样发 Pcm16。
#pragma once
#include <cstdint>
#include <vector>

#include "protocol/rc_wire.h"

namespace rc::audio {

// pcm：交错的双声道 16 位样本，n = 每声道样本数（最多 4096）。返回用的编码，数据写进 out（会清空）
wire::AudioCodec Encode(const int16_t* pcm, int n, std::vector<uint8_t>* out);

// 解出 n 个双声道样本（交错）写进 pcm（会改大小）。数据不完整 / 格式不对返回 false
bool Decode(wire::AudioCodec codec, const uint8_t* data, size_t len, int n, std::vector<int16_t>* pcm);

}  // namespace rc::audio
