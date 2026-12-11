// 启动时检查 Windows 防火墙有没有放行 rc-host 的入站 UDP（只读，不需要管理员）。
// 背景：防火墙按程序路径放行，换个文件夹运行就等于新程序；弹窗没点允许或点了取消，控制端就一直黑屏连不上
// （实机第二轮就是这样）。
#include "host/firewall_check.h"

#include <netfw.h>
#include <windows.h>
#include <wrl/client.h>

#include <cwctype>
#include <string>
#include <thread>
#include <vector>

#include "common/log.h"

namespace rc::host {

namespace {

using Microsoft::WRL::ComPtr;

std::wstring Lower(std::wstring s) {
  for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
  return s;
}

std::wstring Bstr(BSTR b) { return b ? std::wstring(b, SysStringLen(b)) : std::wstring(); }

// "47800" / "47000-48000" / "47800,3389" / "*"
bool PortListHas(const std::wstring& list, uint16_t port) {
  if (list.empty() || list == L"*") return true;
  size_t i = 0;
  while (i < list.size()) {
    size_t j = list.find(L',', i);
    std::wstring item = list.substr(i, j == std::wstring::npos ? std::wstring::npos : j - i);
    size_t dash = item.find(L'-');
    int lo = _wtoi(item.c_str()), hi = dash == std::wstring::npos ? lo : _wtoi(item.c_str() + dash + 1);
    if (port >= lo && port <= hi) return true;
    if (j == std::wstring::npos) break;
    i = j + 1;
  }
  return false;
}

bool IsSelfElevated() {
  HANDLE tok = nullptr;
  TOKEN_ELEVATION e{};
  DWORD n = 0;
  const bool ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) &&
                  GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
  if (tok) CloseHandle(tok);
  return ok;
}

}  // namespace

namespace {

// COM 对象全在本函数作用域内，返回前就全部释放；CoInitialize/CoUninitialize 由调用方在外层做
void CheckFirewallImpl(uint16_t port) {
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  const std::wstring self = Lower(std::wstring(buf, n));

  ComPtr<INetFwPolicy2> policy;
  if (FAILED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy)))) {
    log::Warn("防火墙检查：读不到防火墙设置，跳过");
    return;
  }
  bool any_enabled = false;
  for (long p : {NET_FW_PROFILE2_DOMAIN, NET_FW_PROFILE2_PRIVATE, NET_FW_PROFILE2_PUBLIC}) {
    VARIANT_BOOL on = VARIANT_FALSE;
    if (SUCCEEDED(policy->get_FirewallEnabled(static_cast<NET_FW_PROFILE_TYPE2>(p), &on)) &&
        on == VARIANT_TRUE)
      any_enabled = true;
  }
  if (!any_enabled) {
    log::Info("防火墙检查：Windows 防火墙（域、专用、公用）都是关的，不影响连接");
    return;
  }

  // 按三种网络类型（域、专用、公用）分别看，不只看启动这一刻的。组网工具的虚拟网卡 Windows 一般算「公用网络」，
  // 而防火墙弹窗默认只勾「专用」——这时会建一条只放行专用的规则、外加一条在公用网络上阻止本程序的规则：
  // 局域网、Tailscale 能连，ZeroTier 之类就连不上。开机时组网工具还没起来，「当前网络类型」里没有公用，以前就查不出来
  long allow_mask = 0, block_mask = 0;
  std::vector<ComPtr<INetFwRule>> own_block_rules;  // 专门阻止本程序的规则（防火墙弹窗点了取消时 Windows 会建）
  ComPtr<INetFwRules> rules;
  ComPtr<IUnknown> unk;
  ComPtr<IEnumVARIANT> it;
  if (SUCCEEDED(policy->get_Rules(&rules)) && SUCCEEDED(rules->get__NewEnum(&unk)) && SUCCEEDED(unk.As(&it))) {
    VARIANT v;
    VariantInit(&v);
    ULONG got = 0;
    while (it->Next(1, &v, &got) == S_OK && got == 1) {
      ComPtr<INetFwRule> r;
      if (v.vt == VT_DISPATCH && v.pdispVal && SUCCEEDED(v.pdispVal->QueryInterface(IID_PPV_ARGS(&r)))) {
        VARIANT_BOOL en = VARIANT_FALSE;
        NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
        long rp = 0, proto = 0;
        NET_FW_ACTION act = NET_FW_ACTION_BLOCK;
        BSTR app = nullptr, ports = nullptr;
        r->get_Enabled(&en);
        r->get_Direction(&dir);
        r->get_Profiles(&rp);
        r->get_Protocol(&proto);
        r->get_Action(&act);
        r->get_ApplicationName(&app);
        r->get_LocalPorts(&ports);
        const std::wstring a = Lower(Bstr(app)), pl = Bstr(ports);
        SysFreeString(app);
        SysFreeString(ports);
        const bool proto_ok = proto == NET_FW_IP_PROTOCOL_UDP || proto == NET_FW_IP_PROTOCOL_ANY;
        const bool matches = en == VARIANT_TRUE && dir == NET_FW_RULE_DIR_IN && (rp & NET_FW_PROFILE2_ALL) && proto_ok &&
                             (a == self || (a.empty() && !pl.empty() && pl != L"*" && PortListHas(pl, port)));
        if (matches) (act == NET_FW_ACTION_ALLOW ? allow_mask : block_mask) |= rp;
        if (matches && act == NET_FW_ACTION_BLOCK && a == self) own_block_rules.push_back(r);
      }
      VariantClear(&v);
    }
  }

  const std::string path = log::Narrow(std::wstring(buf, n));
  // 专用、公用都要放行（「域」只有加了公司域的电脑才有，防火墙弹窗里也不显示，不要求）；这两种网络上有阻止规则就算拦着
  constexpr long kNeed = NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC;
  const long missing = (kNeed & ~allow_mask) | (block_mask & kNeed);
  const bool allow = (allow_mask & kNeed) == kNeed, block = (block_mask & kNeed) != 0;
  const bool allow_any = (allow_mask & kNeed) != 0;

  // 以管理员运行时自己修：停用专门阻止本程序的规则，再加一条放行本程序入站 UDP 的规则（所有网络类型）。
  // 用户按说明把程序拷到本机硬盘、以管理员运行后控制端连不上——换了路径，防火墙把它当成新程序拦了
  if ((block || !allow) && IsSelfElevated()) {
    for (auto& r : own_block_rules) r->put_Enabled(VARIANT_FALSE);
    ComPtr<INetFwRule> rule;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rule)))) {
      BSTR name = SysAllocString(L"RemoteControl 被控端 (rc-host)");
      BSTR desc = SysAllocString(L"远程控制被控端接收控制端连接（由 rc-host 以管理员运行时自动添加）");
      BSTR app = SysAllocString(buf);
      rule->put_Name(name);
      rule->put_Description(desc);
      rule->put_ApplicationName(app);
      rule->put_Protocol(NET_FW_IP_PROTOCOL_UDP);
      rule->put_Direction(NET_FW_RULE_DIR_IN);
      rule->put_Action(NET_FW_ACTION_ALLOW);
      rule->put_Profiles(NET_FW_PROFILE2_ALL);
      rule->put_Enabled(VARIANT_TRUE);
      const HRESULT hr = rules ? rules->Add(rule.Get()) : E_FAIL;
      SysFreeString(name);
      SysFreeString(desc);
      SysFreeString(app);
      if (SUCCEEDED(hr)) {
        log::Info("防火墙检查：本程序是管理员权限，已自动添加放行规则{}（{}）",
                  own_block_rules.empty() ? "" : std::format("，并停用了 {} 条阻止本程序的规则", own_block_rules.size()), path);
        return;
      }
      log::Warn("防火墙检查：自动添加放行规则失败 0x{:08X}", static_cast<uint32_t>(hr));
    }
  }

  if (block || (allow_any && !allow)) {
    log::Error(
        "防火墙检查：本程序在【{}】网络上被拦着（规则里放行的网络类型 {}，阻止的 {}；1 域 2 专用 4 公用），"
        "接在这种网络上的网卡收不到控制端的连接。组网工具（ZeroTier、蒲公英、Radmin 等）的网卡一般算公用网络。"
        "处理：开始菜单搜「允许应用通过 Windows 防火墙」→ 更改设置 → 找到 rc-host / RemoteControl，专用和公用都打勾；"
        "被控端以系统服务方式（默认）运行时会自动修好，这条出现说明没有管理员权限（{}）",
        missing == kNeed ? "专用和公用" : (missing & NET_FW_PROFILE2_PUBLIC) ? "公用" : "专用", allow_mask, block_mask, path);
  } else if (!allow) {
    // 从映射盘/共享路径运行时，规则里记的路径写法可能不同，这里会误报；以控制端能不能连上为准
    log::Warn("防火墙检查：没找到放行本程序的规则（从网络盘运行时可能是误报，控制端能连上就忽略）。"
              "如果控制端一直黑屏：防火墙弹窗点「允许」并勾上专用和公用，或在「允许应用通过 Windows 防火墙」里添加 {}",
              path);
  } else {
    log::Info("防火墙检查：已放行本程序");
  }
}

}  // namespace

void CheckFirewall(uint16_t port) {
  // 单独线程：COM 套间只在这个线程里建和拆，不影响主线程（主线程要跑探针窗口的消息循环）
  std::thread t([port] {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CheckFirewallImpl(port);
    if (SUCCEEDED(hr)) CoUninitialize();
  });
  t.join();
}

}  // namespace rc::host
