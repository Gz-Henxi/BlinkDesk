#include "common/openh264_loader.h"

#include <windows.h>

#include "common/log.h"

namespace rc {

const OpenH264Api& LoadOpenH264() {
  static OpenH264Api api = [] {
    OpenH264Api a;
    HMODULE m = LoadLibraryExW(L"openh264-2.4.1-win64.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
    if (!m) {
      log::Error("加载 openh264-2.4.1-win64.dll 失败: {}（应与程序放在同一目录）", GetLastError());
      return a;
    }
    a.CreateEncoder = reinterpret_cast<decltype(a.CreateEncoder)>(GetProcAddress(m, "WelsCreateSVCEncoder"));
    a.DestroyEncoder = reinterpret_cast<decltype(a.DestroyEncoder)>(GetProcAddress(m, "WelsDestroySVCEncoder"));
    a.CreateDecoder = reinterpret_cast<decltype(a.CreateDecoder)>(GetProcAddress(m, "WelsCreateDecoder"));
    a.DestroyDecoder = reinterpret_cast<decltype(a.DestroyDecoder)>(GetProcAddress(m, "WelsDestroyDecoder"));
    a.ok = a.CreateEncoder && a.DestroyEncoder && a.CreateDecoder && a.DestroyDecoder;
    if (!a.ok) log::Error("openh264 DLL 缺少导出函数");
    return a;
  }();
  return api;
}

}  // namespace rc
