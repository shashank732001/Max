# Draws Max's icons with System.Drawing and writes the .ico files that MaxApp.rc embeds:
#   assets\max.ico            the application icon (16-256 px): glassy rounded square, accent blue, white "M"
#   assets\tray_<state>.ico   the notification-area icons (same badge in the orb colour of each state)
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File tools\gui_make_icons.ps1
# Rollback: delete the generated files and rebuild; nothing else depends on this script.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$outDir = Join-Path $PSScriptRoot '..\assets'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

function Get-Mix([System.Drawing.Color]$a, [System.Drawing.Color]$b, [double]$t) {
  $r = [int][math]::Round($a.R + ($b.R - $a.R) * $t)
  $g = [int][math]::Round($a.G + ($b.G - $a.G) * $t)
  $bl = [int][math]::Round($a.B + ($b.B - $a.B) * $t)
  return [System.Drawing.Color]::FromArgb(255, $r, $g, $bl)
}

function Get-RoundedRectPath([single]$x, [single]$y, [single]$w, [single]$h, [single]$r) {
  $p = New-Object System.Drawing.Drawing2D.GraphicsPath
  $d = 2 * $r
  $p.AddArc($x, $y, $d, $d, 180, 90)
  $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
  $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
  $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
  $p.CloseFigure()
  return $p
}

# One square frame of an icon.  $base is the badge colour; $badge adds the red "record" dot (error state).
function New-Frame([int]$size, [System.Drawing.Color]$base, [bool]$badge) {
  $bmp = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
  $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
  $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
  $g.Clear([System.Drawing.Color]::FromArgb(0, 0, 0, 0))
  $m = [single]($size * 0.03)
  $s = [single]($size - 2 * $m)
  $path = Get-RoundedRectPath $m $m $s $s ([single]($size * 0.22))
  $top = Get-Mix $base ([System.Drawing.Color]::White) 0.22
  $bottom = Get-Mix $base ([System.Drawing.Color]::Black) 0.22
  $rect = New-Object System.Drawing.RectangleF $m, $m, $s, $s
  $grad = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect, $top, $bottom, ([single]90)
  $g.FillPath($grad, $path)
  # glass sheen across the upper part
  $sheenRect = New-Object System.Drawing.RectangleF ([single]($m + $s * 0.06)), ([single]($m + $s * 0.03)), ([single]($s * 0.88)), ([single]($s * 0.50))
  $sheen = New-Object System.Drawing.Drawing2D.LinearGradientBrush $sheenRect, ([System.Drawing.Color]::FromArgb(90, 255, 255, 255)), ([System.Drawing.Color]::FromArgb(0, 255, 255, 255)), ([single]90)
  $g.FillEllipse($sheen, $sheenRect)
  # rim: a light edge, like the glass border of the design sheet
  $rimWidth = [single][math]::Max(1.0, $size * 0.02)
  $rim = New-Object System.Drawing.Pen ([System.Drawing.Color]::FromArgb(120, 255, 255, 255)), $rimWidth
  $g.DrawPath($rim, $path)
  # the M: three round-capped strokes
  $pen = New-Object System.Drawing.Pen ([System.Drawing.Color]::White), ([single]($size * 0.115))
  $pen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
  $pen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
  $pen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
  $pts = New-Object 'System.Drawing.PointF[]' 5
  $coords = @(@(0.22, 0.75), @(0.22, 0.25), @(0.50, 0.61), @(0.78, 0.25), @(0.78, 0.75))
  for ($i = 0; $i -lt 5; $i++) {
    $pts[$i] = New-Object System.Drawing.PointF ([single]($size * $coords[$i][0])), ([single]($size * $coords[$i][1]))
  }
  $g.DrawLines($pen, $pts)
  if ($badge) {
    $br = [single]($size * 0.19)
    $cx = [single]($size * 0.80)
    $cy = [single]($size * 0.80)
    $g.FillEllipse([System.Drawing.Brushes]::White, $cx - $br, $cy - $br, 2 * $br, 2 * $br)
    $ir = [single]($size * 0.13)
    $g.FillEllipse((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(255, 240, 84, 98))), $cx - $ir, $cy - $ir, 2 * $ir, 2 * $ir)
  }
  $g.Dispose()
  return $bmp
}

function Write-Ico([string]$path, [int[]]$sizes, [System.Drawing.Color]$base, [bool]$badge) {
  $images = @()
  foreach ($size in $sizes) {
    $bmp = New-Frame $size $base $badge
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $images += , @($size, $ms.ToArray())
    $bmp.Dispose()
  }
  $out = New-Object System.IO.MemoryStream
  $bw = New-Object System.IO.BinaryWriter $out
  $bw.Write([uint16]0)
  $bw.Write([uint16]1)
  $bw.Write([uint16]$images.Count)
  $offset = 6 + 16 * $images.Count
  foreach ($img in $images) {
    $w = if ($img[0] -ge 256) { 0 } else { $img[0] }
    $bw.Write([byte]$w)
    $bw.Write([byte]$w)
    $bw.Write([byte]0)
    $bw.Write([byte]0)
    $bw.Write([uint16]1)
    $bw.Write([uint16]32)
    $bw.Write([uint32]$img[1].Length)
    $bw.Write([uint32]$offset)
    $offset += $img[1].Length
  }
  foreach ($img in $images) { $bw.Write([byte[]]$img[1]) }
  $bw.Flush()
  [System.IO.File]::WriteAllBytes($path, $out.ToArray())
  $bw.Dispose()
  Write-Host "wrote $path ($($images.Count) sizes)"
}

function C([string]$hex) { return [System.Drawing.ColorTranslator]::FromHtml($hex) }

# Application icon: accent periwinkle (the one accent colour of the window).
Write-Ico (Join-Path $outDir 'max.ico') @(16, 20, 24, 32, 40, 48, 64, 96, 128, 256) (C '#4D62E0') $false

# Tray icons: the colours of gui.py ICON_COLORS (idle, listening, busy, confirm, off, error).
$trayIcons = @(
  @{ name = 'idle';      color = '#6074EC'; badge = $false },
  @{ name = 'listening'; color = '#7D93FF'; badge = $false },
  @{ name = 'busy';      color = '#9678FF'; badge = $false },
  @{ name = 'confirm';   color = '#FFB83D'; badge = $false },
  @{ name = 'off';       color = '#767C8C'; badge = $false },
  @{ name = 'error';     color = '#F05462'; badge = $true }
)
foreach ($t in $trayIcons) {
  Write-Ico (Join-Path $outDir ("tray_" + $t.name + ".ico")) @(16, 20, 24, 32) (C $t.color) $t.badge
}
