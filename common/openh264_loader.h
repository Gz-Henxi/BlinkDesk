// 运行时加载 Cisco 预编译的 openh264 DLL（专利授权由 Cisco 承担的前提是使用其官方二进制）。
#pragma once
#include <wels/codec_api.h>

namespace rc {

struct OpenH264Api {
  int (*CreateEncoder)(ISVCEncoder**) = nullptr;
  void (*DestroyEncoder)(ISVCEncoder*) = nullptr;
  long (*CreateDecoder)(ISVCDecoder**) = nullptr;
  void (*DestroyDecoder)(ISVCDecoder*) = nullptr;
  bool ok = false;
};

// 线程安全，首次调用时加载；失败时 ok=false
const OpenH264Api& LoadOpenH264();

}  // namespace rc
