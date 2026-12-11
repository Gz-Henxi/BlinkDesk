# 打发布用的 zip：程序 + DLL + 使用说明。用法：powershell -ExecutionPolicy Bypass -File scripts\package.ps1 [-NoOpenH264]
# -NoOpenH264：不放 OpenH264 的 DLL（Cisco 的专利授权要求用户自己从 Cisco 下载，公开发布的包要加这个）
param([switch]$NoOpenH264)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = Join-Path $root 'build\release\bin'
$stamp = Get-Date -Format 'yyyyMMdd-HHmm'
# 版本号从 common\version.h 读（kVersionTextA），和界面上显示的一致
$version = ([regex]::Match((Get-Content -Raw -Encoding UTF8 (Join-Path $root 'common\version.h')), 'kVersionTextA\[\] = "([^"]+)"')).Groups[1].Value
if (-not $version) { throw '从 common\version.h 读不到版本号' }
$name = "BlinkDesk-$version-win64-$stamp"
$stage = Join-Path $root "dist\$name"
New-Item -ItemType Directory -Force $stage | Out-Null
# rc-tests.exe 只在开发机上跑，不随包发
$files = @('RemoteControl.exe', 'rc-host.exe', 'rc-client.exe')
if (-not $NoOpenH264) { $files += 'openh264-2.4.1-win64.dll' }
foreach ($f in $files) {
  Copy-Item (Join-Path $bin $f) $stage
}
# zip 里用英文文件名：PowerShell 5.1 打包的中文文件名在别的机器上可能解压成乱码
Copy-Item (Join-Path $root 'docs\使用说明.md') (Join-Path $stage 'README.md')
Copy-Item (Join-Path $root 'docs\screenshot-main.png') $stage  # README 里的主窗口截图
Copy-Item (Join-Path $root 'docs\screenshot-tabs.png') $stage  # README 里的标签栏截图
Copy-Item (Join-Path $root 'LICENSE') (Join-Path $stage 'LICENSE.txt')
Copy-Item (Join-Path $root 'THIRD_PARTY_NOTICES.md') $stage
$deliver = Join-Path $root 'dist'
$zip = Join-Path $deliver "$name.zip"
if (Test-Path $zip) { Remove-Item $zip -Confirm:$false }
Compress-Archive -Path "$stage\*" -DestinationPath $zip
Get-FileHash $zip -Algorithm SHA256 | Format-List
Write-Host "已生成 $zip"
