@echo off
chcp 65001 >nul
rem 编译全部程序（RemoteControl / rc-host / rc-client / rc-tests）。用法：scripts\build.cmd [release^|debug]
setlocal
set PRESET=%1
if "%PRESET%"=="" set PRESET=release
set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -products * -latest -property installationPath`) do set VSDIR=%%i
if not defined VSDIR (
  echo 找不到 Visual Studio / Build Tools
  exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
cmake --preset %PRESET% || exit /b 1
cmake --build --preset %PRESET% || exit /b 1
echo.
echo 输出目录：%CD%\build\%PRESET%\bin
