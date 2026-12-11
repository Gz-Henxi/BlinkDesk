# 生成 BlinkDesk 图标：app\blinkdesk.ico（16～256 共 10 个尺寸，PNG 压缩）
# 设计原稿：工作区\图标设计\BlinkDesk-风格小样-20261205.html 的 D。用 GDI+ 按 96×96 坐标画，4 倍超采样后缩小。
# 大图（≥64）细线 + 底座 + 发光眨眼线；中图（32～48）加粗、去底座；小图（≤24）再加粗、去渐变底
param([string]$Out = (Join-Path $PSScriptRoot '..\app\blinkdesk.ico'), [string]$PngDir = '')
Add-Type -AssemblyName System.Drawing
$ErrorActionPreference = 'Stop'

function New-RoundPath([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
  $p = New-Object Drawing.Drawing2D.GraphicsPath
  $d = 2 * $r
  $p.AddArc($x, $y, $d, $d, 180, 90); $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
  $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90); $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
  $p.CloseFigure(); return $p
}
function C([string]$hex, [int]$a = 255) { $c = [Drawing.ColorTranslator]::FromHtml($hex); [Drawing.Color]::FromArgb($a, $c) }

function Draw-Icon([int]$size) {
  $ss = 4; $S = $size * $ss
  $bmp = New-Object Drawing.Bitmap $S, $S, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [Drawing.Graphics]::FromImage($bmp)
  $g.SmoothingMode = 'AntiAlias'; $g.PixelOffsetMode = 'HighQuality'; $g.Clear([Drawing.Color]::Transparent)
  $g.ScaleTransform($S / 96.0, $S / 96.0)
  $variant = if ($size -le 24) { 'small' } elseif ($size -le 48) { 'mid' } else { 'big' }
  # 底板
  $tile = New-RoundPath 0 0 96 96 24
  if ($variant -eq 'small') { $bg = New-Object Drawing.SolidBrush (C '#16181C') }
  else { $bg = New-Object Drawing.Drawing2D.LinearGradientBrush ((New-Object Drawing.RectangleF 0, -1, 96, 98), (C '#2A2D33'), (C '#0E0F12'), 90.0) }
  $g.FillPath($bg, $tile)
  if ($variant -eq 'big') { $g.DrawPath((New-Object Drawing.Pen (C '#FFFFFF' 26), 1.5), (New-RoundPath 0.75 0.75 94.5 94.5 23.3)) }
  # 屏幕框、眨眼线
  switch ($variant) {
    'big'   { $fr = @(18, 24, 60, 44, 10, 4); $ln = @(30, 44, 36, 5) }
    'mid'   { $fr = @(14, 22, 68, 50, 11, 7); $ln = @(28, 43, 40, 8) }
    'small' { $fr = @(10, 18, 76, 60, 12, 10); $ln = @(26, 42, 44, 12) }
  }
  $pen = New-Object Drawing.Pen (C '#F2F3F5'), $fr[5]
  $g.DrawPath($pen, (New-RoundPath $fr[0] $fr[1] $fr[2] $fr[3] $fr[4]))
  if ($variant -eq 'big') {
    $pen.StartCap = 'Round'; $pen.EndCap = 'Round'; $g.DrawLine($pen, 38, 76, 58, 76)
    # 发光：几层逐渐变大、变淡的胶囊
    foreach ($k in 4, 3, 2, 1) {
      $e = 1.4 * $k
      $glow = New-Object Drawing.Drawing2D.LinearGradientBrush ((New-Object Drawing.RectangleF ($ln[0] - $e - 1), 0, ($ln[2] + 2 * $e + 2), 10)), (C '#5EF0D0' (18 + 6 * (4 - $k))), (C '#3FA8FF' (18 + 6 * (4 - $k))), 0.0
      $g.FillPath($glow, (New-RoundPath ($ln[0] - $e) ($ln[1] - $e) ($ln[2] + 2 * $e) ($ln[3] + 2 * $e) ($ln[3] / 2 + $e)))
    }
  }
  $lb = New-Object Drawing.Drawing2D.LinearGradientBrush ((New-Object Drawing.RectangleF ($ln[0] - 1), 0, ($ln[2] + 2), 10)), (C '#5EF0D0'), (C '#3FA8FF'), 0.0
  $g.FillPath($lb, (New-RoundPath $ln[0] $ln[1] $ln[2] $ln[3] ($ln[3] / 2)))
  $g.Dispose()
  # 缩到目标尺寸
  $dst = New-Object Drawing.Bitmap $size, $size, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g2 = [Drawing.Graphics]::FromImage($dst)
  $g2.InterpolationMode = 'HighQualityBicubic'; $g2.PixelOffsetMode = 'HighQuality'; $g2.CompositingQuality = 'HighQuality'
  $g2.Clear([Drawing.Color]::Transparent)
  $ia = New-Object Drawing.Imaging.ImageAttributes; $ia.SetWrapMode('TileFlipXY')
  $g2.DrawImage($bmp, (New-Object Drawing.Rectangle 0, 0, $size, $size), 0, 0, $S, $S, 'Pixel', $ia)
  $g2.Dispose(); $bmp.Dispose()
  $ms = New-Object IO.MemoryStream; $dst.Save($ms, [Drawing.Imaging.ImageFormat]::Png)
  if ($PngDir) { $dst.Save((Join-Path $PngDir "BlinkDesk-$size.png"), [Drawing.Imaging.ImageFormat]::Png) }
  $dst.Dispose(); return , $ms.ToArray()
}

$sizes = 16, 20, 24, 32, 40, 48, 64, 96, 128, 256
$pngs = foreach ($s in $sizes) { , (Draw-Icon $s) }
$ms = New-Object IO.MemoryStream; $w = New-Object IO.BinaryWriter $ms
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$off = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
  $s = $sizes[$i]; $b = if ($s -ge 256) { 0 } else { $s }
  $w.Write([byte]$b); $w.Write([byte]$b); $w.Write([byte]0); $w.Write([byte]0)
  $w.Write([uint16]1); $w.Write([uint16]32); $w.Write([uint32]$pngs[$i].Length); $w.Write([uint32]$off)
  $off += $pngs[$i].Length
}
foreach ($p in $pngs) { $w.Write($p) }
$w.Flush(); [IO.File]::WriteAllBytes([IO.Path]::GetFullPath($Out), $ms.ToArray())
"已生成 $([IO.Path]::GetFullPath($Out))（$($ms.Length) 字节，$($sizes.Count) 个尺寸）"
