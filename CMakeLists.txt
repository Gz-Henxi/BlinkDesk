cmake_minimum_required(VERSION 3.24)
project(blinkdesk VERSION 1.0.1 LANGUAGES C CXX)

# BlinkDesk 构建入口：RemoteControl.exe（界面）、rc-host（被控端）、rc-client（控制端）、rc-tests（单元测试）
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # 静态 CRT，目标机不必装运行库
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(NOT MSVC)
  message(FATAL_ERROR "只支持 MSVC")
endif()
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/Zc:__cplusplus>" "$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8;/MP>")
# exe 里只记 pdb 文件名，不带本机路径（发出去的程序不暴露编译机的目录）
add_link_options(/PDBALTPATH:%_PDB%)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00)

set(OPENH264_DLL ${CMAKE_SOURCE_DIR}/third_party/openh264/bin/openh264-2.4.1-win64.dll)

# ---------- 公共库 ----------
add_library(rc_common STATIC
  common/log.cpp
  common/udp_socket.cpp
  common/openh264_loader.cpp
  common/device_auth.cpp
  common/clipboard_sync.cpp
  common/secure_channel.cpp
  common/hotkeys.cpp
  common/ui_dialog.cpp
  common/audio_codec.cpp
  common/file_transfer.cpp
  common/file_clipboard.cpp
  common/net_scope.cpp
  third_party/monocypher/monocypher.c
)
target_include_directories(rc_common PUBLIC ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/third_party/openh264/include)
target_link_libraries(rc_common PUBLIC ws2_32 iphlpapi bcrypt windowscodecs ole32 user32 gdi32 shell32 gdiplus)

# ---------- 被控端 ----------
add_executable(rc-host
  app/blinkdesk.rc
  host/host_main.cpp
  host/capture/dda_capturer.cpp
  host/capture/gdi_capturer.cpp
  host/encode/nvenc_encoder.cpp
  host/encode/openh264_encoder.cpp
  host/encode/encoder_factory.cpp
  host/transport/video_sender.cpp
  host/input/sendinput_injector.cpp
  host/probe_window.cpp
  host/firewall_check.cpp
  host/vdd/parsec_vdd.cpp
  host/vdd/vdd_install.cpp
  host/service.cpp
  host/input_desktop.cpp
  host/audio/loopback_capture.cpp
  host/cursor_hide.cpp
  host/drop_folder.cpp
  host/host_panel.cpp
)
target_include_directories(rc-host PRIVATE ${CMAKE_SOURCE_DIR}/third_party/nvenc/include)
target_link_libraries(rc-host PRIVATE rc_common d3d11 dxgi winmm setupapi winhttp wintrust crypt32 shell32 ole32 wtsapi32 userenv oleaut32 uiautomationcore)

# ---------- 控制端 ----------
add_executable(rc-client
  app/blinkdesk.rc
  client/client_main.cpp
  client/session_window.cpp
  client/transport/video_receiver.cpp
  client/decode/mf_decoder.cpp
  client/decode/openh264_decoder.cpp
  client/render/d3d11_renderer.cpp
  client/latency_probe.cpp
  client/audio/audio_player.cpp
)
target_link_libraries(rc-client PRIVATE rc_common d3d11 dxgi d3dcompiler d2d1 dwrite mfplat mfuuid wmcodecdspuuid winmm dwmapi)

# ---------- 图形界面（外壳：启动 rc-host / rc-client） ----------
add_executable(rc-app WIN32 app/app_main.cpp app/blinkdesk.rc)
set_target_properties(rc-app PROPERTIES OUTPUT_NAME "RemoteControl")
target_link_libraries(rc-app PRIVATE rc_common comctl32 iphlpapi shell32 ole32 mpr gdiplus dwmapi uxtheme crypt32 dxgi)

# ---------- 单元测试（无第三方框架） ----------
add_executable(rc-tests tests/tests_main.cpp client/transport/video_receiver.cpp host/transport/video_sender.cpp)
target_link_libraries(rc-tests PRIVATE rc_common)

# OpenH264 的 DLL 不进仓库（Cisco 的专利授权要求从 Cisco 单独下载），没有也能编译；没有 NVIDIA 显卡时编码 / 软解要用它，见 README
if(EXISTS ${OPENH264_DLL})
  foreach(t rc-host rc-client rc-tests)
    add_custom_command(TARGET ${t} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OPENH264_DLL} $<TARGET_FILE_DIR:${t}>)
  endforeach()
else()
  message(WARNING "没找到 ${OPENH264_DLL}：能编译，但没有 NVIDIA 显卡的被控端编不了码。下载方法见 README")
endif()
