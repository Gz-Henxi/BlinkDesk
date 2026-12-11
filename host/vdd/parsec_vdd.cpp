#include "host/vdd/parsec_vdd.h"

#include <setupapi.h>

#include <algorithm>
#include <chrono>
#include <set>

#include "common/log.h"

namespace rc::host {

namespace {

// {00b41627-04c4-429e-a26e-0265cf50c8fa}：Parsec Virtual Display Adapter 的设备接口
const GUID kVddAdapterGuid = {0x00b41627, 0x04c4, 0x429e, {0xa2, 0x6e, 0x02, 0x65, 0xcf, 0x50, 0xc8, 0xfa}};
constexpr DWORD kIoctlAdd = 0x0022e004;
constexpr DWORD kIoctlRemove = 0x0022a008;
constexpr DWORD kIoctlUpdate = 0x0022a00c;
constexpr DWORD kIoctlVersion = 0x0022e010;
constexpr wchar_t kAdapterString[] = L"Parsec Virtual Display Adapter";

// 当前属于 Parsec 虚拟显示器的 GDI 设备名集合（只算已接入桌面的）
std::set<std::wstring> VirtualDisplayNames() {
  std::set<std::wstring> names;
  DISPLAY_DEVICEW dd{sizeof(dd)};
  for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i, dd = DISPLAY_DEVICEW{sizeof(dd)}) {
    if (wcsstr(dd.DeviceString, kAdapterString) && (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
      names.insert(dd.DeviceName);
  }
  return names;
}

}  // namespace

std::vector<VirtualMode> ParseVirtualModes(const std::wstring& spec) {
  std::vector<VirtualMode> out;
  size_t i = 0;
  while (i < spec.size()) {
    size_t j = spec.find(L',', i);
    std::wstring item = spec.substr(i, j == std::wstring::npos ? std::wstring::npos : j - i);
    VirtualMode m;
    if (swscanf_s(item.c_str(), L"%dx%d@%d", &m.width, &m.height, &m.hz) >= 2 && m.width >= 640 && m.height >= 480)
      out.push_back(m);
    if (j == std::wstring::npos) break;
    i = j + 1;
  }
  return out;
}

ParsecVdd::~ParsecVdd() {
  RemoveAll();
  stop_ = true;
  if (ping_.joinable()) ping_.join();
  if (dev_ != INVALID_HANDLE_VALUE) CloseHandle(dev_);
}

bool ParsecVdd::Open() {
  HDEVINFO info = SetupDiGetClassDevsW(&kVddAdapterGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (info == INVALID_HANDLE_VALUE) {
    log::Error("虚拟屏：查询驱动失败 {}", GetLastError());
    return false;
  }
  SP_DEVICE_INTERFACE_DATA ifd{sizeof(ifd)};
  for (DWORD i = 0; dev_ == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(info, nullptr, &kVddAdapterGuid, i, &ifd);
       ++i) {
    DWORD need = 0;
    SetupDiGetDeviceInterfaceDetailW(info, &ifd, nullptr, 0, &need, nullptr);
    std::vector<uint8_t> buf(need);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (!SetupDiGetDeviceInterfaceDetailW(info, &ifd, detail, need, nullptr, nullptr)) continue;
    dev_ = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED |
                                          FILE_FLAG_WRITE_THROUGH,
                       nullptr);
    if (dev_ == INVALID_HANDLE_VALUE) log::Error("虚拟屏：打开驱动设备失败 {}（权限不够时请以管理员身份运行）", GetLastError());
  }
  SetupDiDestroyDeviceInfoList(info);
  if (dev_ == INVALID_HANDLE_VALUE) {
    log::Error("虚拟屏：没找到 Parsec 虚拟显示器驱动。请先从 https://builds.parsec.app/vdd/parsec-vdd-0.41.0.0.exe 下载安装");
    return false;
  }
  DWORD v = 0;
  if (Ioctl(kIoctlVersion, nullptr, 0, &v, 1000)) version_ = static_cast<int>(v);
  log::Info("虚拟屏：Parsec VDD 驱动已连接（版本 0.{}）", version_);
  ping_ = std::thread(&ParsecVdd::KeepAlive, this);
  return true;
}

bool ParsecVdd::Ioctl(DWORD code, const void* in, size_t in_len, DWORD* out, DWORD timeout_ms) {
  uint8_t inbuf[32]{};  // 驱动固定收 32 字节输入
  if (in && in_len) std::memcpy(inbuf, in, std::min(in_len, sizeof(inbuf)));
  DWORD result = 0, got = 0;
  OVERLAPPED ov{};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::lock_guard lk(mu_);
  BOOL ok = DeviceIoControl(dev_, code, inbuf, sizeof(inbuf), &result, sizeof(result), nullptr, &ov);
  if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResultEx(dev_, &ov, &got, timeout_ms, FALSE);
  if (!ok) {
    CancelIoEx(dev_, &ov);
    GetOverlappedResult(dev_, &ov, &got, TRUE);
  }
  CloseHandle(ov.hEvent);
  if (out) *out = result;
  return ok != FALSE;
}

void ParsecVdd::KeepAlive() {
  while (!stop_) {
    Ioctl(kIoctlUpdate, nullptr, 0, nullptr, 1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
  }
}

int ParsecVdd::Add() {
  DWORD idx = 0;
  if (!Ioctl(kIoctlAdd, nullptr, 0, &idx, 5000) || idx == 0xFFFFFFFF) {
    log::Error("虚拟屏：添加失败");
    return -1;
  }
  Ioctl(kIoctlUpdate, nullptr, 0, nullptr, 1000);
  added_.push_back(static_cast<int>(idx));
  return static_cast<int>(idx);
}

void ParsecVdd::Remove(int idx) {
  if (dev_ == INVALID_HANDLE_VALUE || idx < 0) return;
  const uint16_t be = static_cast<uint16_t>(((idx & 0xFF) << 8) | ((idx >> 8) & 0xFF));  // 驱动要大端
  Ioctl(kIoctlRemove, &be, sizeof(be), nullptr, 1000);
  Ioctl(kIoctlUpdate, nullptr, 0, nullptr, 1000);
  added_.erase(std::remove(added_.begin(), added_.end(), idx), added_.end());
  log::Info("虚拟屏：已移除序号 {}", idx);
}

void ParsecVdd::RemoveAll() {
  if (dev_ == INVALID_HANDLE_VALUE) return;
  for (int idx : added_) {
    const uint16_t be = static_cast<uint16_t>(((idx & 0xFF) << 8) | ((idx >> 8) & 0xFF));  // 驱动要大端
    Ioctl(kIoctlRemove, &be, sizeof(be), nullptr, 1000);
  }
  if (!added_.empty()) log::Info("虚拟屏：已移除 {} 块", added_.size());
  added_.clear();
  Ioctl(kIoctlUpdate, nullptr, 0, nullptr, 1000);
}

std::vector<std::wstring> SetupVirtualDisplays(ParsecVdd* vdd, const std::vector<VirtualMode>& modes) {
  const auto before = VirtualDisplayNames();
  for (size_t i = 0; i < modes.size(); ++i)
    if (vdd->Add() < 0) return {};

  // 等系统把新屏接入桌面（通常 1～2 秒）
  std::vector<std::wstring> fresh;
  for (int t = 0; t < 50 && fresh.size() < modes.size(); ++t) {
    Sleep(100);
    fresh.clear();
    for (auto& n : VirtualDisplayNames())
      if (!before.count(n)) fresh.push_back(n);
  }
  if (fresh.size() < modes.size()) {
    log::Error("虚拟屏：加了 {} 块，系统只识别出 {} 块", modes.size(), fresh.size());
    return {};
  }
  // \\.\DISPLAY10 要排在 \\.\DISPLAY9 后面：按编号数值排序，保证和添加顺序一致
  std::sort(fresh.begin(), fresh.end(), [](const std::wstring& a, const std::wstring& b) {
    return _wtoi(a.c_str() + 11) < _wtoi(b.c_str() + 11);
  });
  fresh.resize(modes.size());

  // 从左到右排在现有桌面的右边（物理屏和之前加的虚拟屏都算），和控制端的左右布局一致
  // 「+」会在连接中途再加，所以之前加的虚拟屏也要算进去，不然新屏会叠在旧虚拟屏上
  int x = 0;
  {
    const std::set<std::wstring> fresh_set(fresh.begin(), fresh.end());
    DISPLAY_DEVICEW dd{sizeof(dd)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i, dd = DISPLAY_DEVICEW{sizeof(dd)}) {
      if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) || fresh_set.count(dd.DeviceName)) continue;
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      if (EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm))
        x = std::max(x, static_cast<int>(dm.dmPosition.x + dm.dmPelsWidth));
    }
  }
  for (size_t i = 0; i < fresh.size(); ++i) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    dm.dmPelsWidth = modes[i].width;
    dm.dmPelsHeight = modes[i].height;
    dm.dmDisplayFrequency = modes[i].hz;
    dm.dmPosition = {x, 0};
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
    LONG r = ChangeDisplaySettingsExW(fresh[i].c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) {
      // 驱动没这个模式：退一步只设分辨率，让系统挑刷新率
      dm.dmFields &= ~DM_DISPLAYFREQUENCY;
      r = ChangeDisplaySettingsExW(fresh[i].c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    }
    log::Info("虚拟屏 {}：{} {}x{}@{} 位置 ({},0) {}", i + 1, log::Narrow(fresh[i]), modes[i].width, modes[i].height,
              modes[i].hz, x, r == DISP_CHANGE_SUCCESSFUL ? "" : std::format("设置失败 {}（驱动不支持这个分辨率？）", r));
    x += modes[i].width;
  }
  ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);  // 一次性生效
  Sleep(500);
  return fresh;
}

}  // namespace rc::host
