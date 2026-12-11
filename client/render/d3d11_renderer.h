// D3D11 低延迟渲染（FR-207）：翻转模型交换链、最大帧延迟 1、可等待对象、支持撕裂（非 vsync）。
#pragma once
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <atomic>
#include <string>

#include "client/toolbar.h"

#include "client/decode/decoder.h"

namespace rc::client {

using Microsoft::WRL::ComPtr;

class D3D11Renderer {
 public:
  ~D3D11Renderer();
  bool Init(HWND hwnd);
  ID3D11Device* device() const { return dev_.Get(); }
  const std::string& adapter_name() const { return adapter_name_; }
  bool tearing() const { return tearing_; }

  // 等交换链可以接新帧（最多 timeout_ms），返回 false 表示超时
  bool WaitReady(int timeout_ms);
  // 把解码结果拷进自己的纹理。只能在解码回调里调用（帧数据只在回调期间有效）
  bool Upload(const DecodedFrame& f);
  // 画到后缓冲。visible_w/h 为画面真实尺寸（编码尺寸可能有对齐填充）
  void Draw(int visible_w, int visible_h);
  // 读取探针色块是否为白色（必须在 Draw 之后、Present 之前）。src_x/src_y 为画面像素坐标
  bool ReadProbe(int src_x, int src_y, bool* white);
  // 先叠加参数浮层（在 ReadProbe 之后，不影响延迟测量），再上屏
  void Present();

  // 画面在窗口客户区里的矩形（信箱模式），输入映射要用；线程安全地读取
  RECT video_rect() const;

  // 半透明参数浮层（左上角）：任意线程设置文字；Ctrl+Alt+S 开关
  void SetOverlayText(std::wstring text);
  void ToggleOverlay() { overlay_on_ = !overlay_on_; }
  bool overlay_on() const { return overlay_on_; }
  // 文件传输侧边栏：贴在画面右边。
  // 收起时只有一个小把手（带竖向进度条），点一下展开；展开后有「收起」和「取消」。任意线程设置，渲染线程画
  struct SideInfo {
    bool show = false;    // 有传输要显示
    bool open = false;    // 展开
    int state = 0;        // 0 进行中，1 完成，2 失败 / 已取消
    std::wstring head;    // 第一行（青字）：正在传给对方 / 已传到… / 文件没传完
    std::wstring line1;   // 第二行：几个文件、多大
    std::wstring line2;   // 进度条下面：百分比、速度
    float frac = -1.0f;   // 进度条 0～1，<0 不画
    bool cancel = false;  // 画「取消」按钮
  };
  enum class SideHit { None, Body, Handle, Close, Cancel };
  void SetSide(const SideInfo& s);
  SideHit HitSide(POINT client_pt);
  // 顶部工具条（会话窗口线程设置，渲染线程画）
  void SetToolbar(const Toolbar& tb);
  // 画面显示方式：fit = 等比缩放到窗口；否则 1:1，画面比窗口大时按 pan（0～1）决定看哪一部分
  void SetView(bool fit, float pan_x, float pan_y) {
    fit_ = fit;
    pan_x_ = pan_x;
    pan_y_ = pan_y;
  }

 private:
  bool InitOverlay();
  void DrawOverlay();
  bool CreateShaders();
  bool EnsureSwapChainSize();
  bool EnsureTextures(int w, int h, bool gpu);

  HWND hwnd_ = nullptr;
  ComPtr<ID3D11Device> dev_;
  ComPtr<ID3D11DeviceContext> ctx_;
  ComPtr<IDXGISwapChain2> swap_;
  HANDLE waitable_ = nullptr;
  ComPtr<ID3D11RenderTargetView> rtv_;
  int sw_ = 0, sh_ = 0;
  bool tearing_ = false;
  std::string adapter_name_;

  ComPtr<ID3D11VertexShader> vs_;
  ComPtr<ID3D11PixelShader> ps_;
  ComPtr<ID3D11SamplerState> sampler_;
  ComPtr<ID3D11Buffer> cb_;

  // GPU 路径：一张可采样的 NV12；CPU 路径：R8 + R8G8 两张
  bool nv12_srv_ok_ = false;
  bool cur_gpu_ = false;
  int tex_w_ = 0, tex_h_ = 0;
  ComPtr<ID3D11Texture2D> nv12_;
  ComPtr<ID3D11Texture2D> ytex_, uvtex_;
  ComPtr<ID3D11Texture2D> readback_;  // 不支持 NV12 采样时的回读中转
  ComPtr<ID3D11ShaderResourceView> ysrv_, uvsrv_;
  ComPtr<ID3D11Texture2D> probe_staging_;
  bool has_frame_ = false;
  int probe_ref_w_ = 0, probe_ref_h_ = 0;  // 最近一次 Draw 的画面尺寸

  mutable SRWLOCK rect_lock_ = SRWLOCK_INIT;
  RECT video_rect_{};

  // 参数浮层（Direct2D + DirectWrite 画在后缓冲上）
  ComPtr<ID2D1Factory1> d2d_factory_;
  ComPtr<ID2D1Device> d2d_dev_;
  ComPtr<ID2D1DeviceContext> d2d_ctx_;
  ComPtr<ID2D1Bitmap1> d2d_target_;  // 指向当前后缓冲；交换链改大小前必须释放
  ComPtr<IDWriteFactory> dw_factory_;
  ComPtr<IDWriteTextFormat> text_format_;
  ComPtr<ID2D1SolidColorBrush> bg_brush_, fg_brush_;
  ComPtr<ID2D1SolidColorBrush> accent_brush_;  // 风格 A 的青色，按需改透明度
  ComPtr<IDWriteTextFormat> tool_format_;     // 工具条文字（居中）
  ComPtr<IDWriteTextFormat> icon_format_;     // 标题栏按钮图标（Segoe MDL2 Assets，居中）
  SRWLOCK toolbar_lock_ = SRWLOCK_INIT;
  Toolbar toolbar_;
  std::atomic<bool> overlay_on_{true};
  std::atomic<bool> fit_{true};
  std::atomic<float> pan_x_{0.5f}, pan_y_{0.5f};
  SRWLOCK overlay_lock_ = SRWLOCK_INIT;
  std::wstring overlay_text_;
  SideInfo side_;
  // 上一次画出来的位置（客户区像素），overlay_lock_ 保护；没画就是空矩形
  D2D1_RECT_F side_handle_r_{}, side_panel_r_{}, side_close_r_{}, side_cancel_r_{};
  float side_fmt_scale_ = 0;  // 下面三个字体按这个缩放建的（窗口换到不同 DPI 的屏会重建）
  ComPtr<IDWriteTextFormat> side_head_fmt_, side_body_fmt_, side_icon_fmt_;
  void DrawSide(const SideInfo& s);
};

}  // namespace rc::client
