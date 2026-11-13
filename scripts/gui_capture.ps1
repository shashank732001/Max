# Smoke test and screenshots of MaxApp.exe in --demo mode (no assistant, no vault, no shortcut is created).
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\gui_capture.ps1 [-Exe build-gui\bin\MaxApp.exe]
# It launches the demo, captures ONLY the Max window rectangle (and the passphrase dialog rectangle) at fixed times of the
# demo timeline (src\gui\demo.cpp), answers the fake passphrase dialog, opens the settings popover with a real click,
# checks close-to-tray, the second-instance hand-off, the tray icon (from the demo log) and Quit (no process left).
param(
  [string]$Exe = (Join-Path $PSScriptRoot '..\build-gui\bin\MaxApp.exe'),
  [string]$OutDir = (Join-Path $PSScriptRoot '..\docs\ui'),
  [string]$Scratch = (Join-Path $env:TEMP 'MaxAppDemo\capture')
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
$Exe = (Resolve-Path $Exe).Path
New-Item -ItemType Directory -Force -Path $OutDir, $Scratch | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$log = Join-Path $Scratch 'demo.log'
$startup = Join-Path $Scratch 'Startup'
Remove-Item -Force -ErrorAction SilentlyContinue $log

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class W {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindow(string cls, string title);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern uint RegisterWindowMessage(string s);
  [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint flags, uint dx, uint dy, uint data, UIntPtr extra);
  [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr h, uint attr, out RECT r, uint size);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
  [DllImport("user32.dll")] public static extern IntPtr FindWindowEx(IntPtr p, IntPtr c, string cls, IntPtr title);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
}
"@

# Raises a window above the others (topmost toggle) and makes it the foreground window, so CopyFromScreen sees it.
function Bring-Front([IntPtr]$h) {
  if ([W]::GetForegroundWindow() -ne $h) {
    # Alt down/up lets this process take the foreground; never when it already has it (Alt would put the window in menu mode)
    [W]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero)
    [W]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
  }
  [void][W]::SetWindowPos($h, [IntPtr]::new(-1), 0, 0, 0, 0, 0x0003)   # HWND_TOPMOST, no move/size
  [void][W]::SetWindowPos($h, [IntPtr]::new(-2), 0, 0, 0, 0, 0x0003)   # HWND_NOTOPMOST
  [void][W]::SetForegroundWindow($h)
  Start-Sleep -Milliseconds 350
}

function Get-Frame([IntPtr]$h) {
  # the visible frame (DWMWA_EXTENDED_FRAME_BOUNDS = 9): without the invisible shadow border
  $r = New-Object W+RECT
  [void][W]::DwmGetWindowAttribute($h, 9, [ref]$r, [uint32][System.Runtime.InteropServices.Marshal]::SizeOf([type][W+RECT]))
  return $r
}

function Save-Rect([IntPtr]$h, [string]$name) {
  Bring-Front $h
  $r = Get-Frame $h
  $w = $r.Right - $r.Left
  $ht = $r.Bottom - $r.Top
  $bmp = New-Object System.Drawing.Bitmap $w, $ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($r.Left, $r.Top, 0, 0, $bmp.Size)
  $path = Join-Path $OutDir $name
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
  $g.Dispose(); $bmp.Dispose()
  Write-Output ("captured {0} ({1}x{2})" -f $name, $w, $ht)
}

$t0 = [System.Diagnostics.Stopwatch]::StartNew()
function At([double]$sec) {
  $wait = $sec - $t0.Elapsed.TotalSeconds
  if ($wait -gt 0) { Start-Sleep -Milliseconds ([int]($wait * 1000)) }
}

$proc = Start-Process -FilePath $Exe -ArgumentList @('--demo', '--log-file', $log, '--startup-dir', $startup) -PassThru
$hwnd = [IntPtr]::Zero
for ($i = 0; $i -lt 100 -and $hwnd -eq [IntPtr]::Zero; $i++) {
  Start-Sleep -Milliseconds 100
  $hwnd = [W]::FindWindow('MaxAppWindow', 'Max')
}
if ($hwnd -eq [IntPtr]::Zero) { throw 'the Max window did not appear' }
Write-Output ("window found after {0:N1} s" -f $t0.Elapsed.TotalSeconds)

# passphrase dialog (the demo asks at 1.5 s): capture it, answer it with a fake value
$dlg = [IntPtr]::Zero
for ($i = 0; $i -lt 80 -and $dlg -eq [IntPtr]::Zero; $i++) {   # poll: the demo shows the dialog at about 1.5-2.5 s
  Start-Sleep -Milliseconds 100
  $dlg = [W]::FindWindowEx([IntPtr]::Zero, [IntPtr]::Zero, 'MaxPromptDialog', [IntPtr]::Zero)   # class only: its title is empty
}
if ($dlg -ne [IntPtr]::Zero) { Save-Rect $dlg 'gui-passphrase.png' } else { Write-Output 'passphrase dialog NOT found' }
if ($dlg -ne [IntPtr]::Zero) {
  Bring-Front $dlg
  [System.Windows.Forms.SendKeys]::SendWait('demo')
  Start-Sleep -Milliseconds 300
  Save-Rect $dlg 'gui-passphrase-typed.png'   # the typed value must show only as dots
  [System.Windows.Forms.SendKeys]::SendWait('{ENTER}')
  Write-Output 'passphrase dialog answered (fake value)'
}

# each state is captured when the demo log says it has started (the demo clock starts after the window appears)
function Wait-State([string]$state) {
  $deadline = (Get-Date).AddSeconds(90)
  while ((Get-Date) -lt $deadline) {
    if ((Test-Path $log) -and (Select-String -Path $log -Pattern ("gui: state " + $state + "\s*$") -Quiet)) { return }
    Start-Sleep -Milliseconds 80
  }
  Write-Output ("state {0} was not seen in the demo log" -f $state)
}
Wait-State 'idle';       Save-Rect $hwnd 'gui-idle.png'
Wait-State 'listening';  Save-Rect $hwnd 'gui-listening.png'
Wait-State 'thinking';   Save-Rect $hwnd 'gui-thinking.png'
Wait-State 'speaking';   Save-Rect $hwnd 'gui-speaking.png'
Wait-State 'confirming'; Save-Rect $hwnd 'gui-confirming.png'

# settings popover: a real click on the round settings button (logical 287,511 of the 380-wide client area)
At 32.0
$cl = New-Object W+RECT
[void][W]::GetClientRect($hwnd, [ref]$cl)
$pt = New-Object W+POINT
$pt.X = 0; $pt.Y = 0
[void][W]::ClientToScreen($hwnd, [ref]$pt)
$dpi = [W]::GetDpiForWindow($hwnd)
$sx = [int]($pt.X + 287 * $dpi / 96.0)
$sy = [int]($pt.Y + 511 * $dpi / 96.0)
Bring-Front $hwnd
[void][W]::SetCursorPos($sx, $sy)
[W]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)
[W]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)
At 33.2; Save-Rect $hwnd 'gui-settings.png'
# close the popover again with a click on the card (outside the popover) so the window is left in a normal state
$cx = [int]($pt.X + 180 * $dpi / 96.0); $cy = [int]($pt.Y + 260 * $dpi / 96.0)
[void][W]::SetCursorPos($cx, $cy)
[W]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero); [W]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)

# CPU and memory while the orb animates (confirming state)
At 35.0
$cpu0 = $proc.TotalProcessorTime
$wall0 = $t0.Elapsed.TotalSeconds
At 45.0
$cpu1 = (Get-Process -Id $proc.Id).TotalProcessorTime
$wall1 = $t0.Elapsed.TotalSeconds
$cores = [Environment]::ProcessorCount
$cpuPct = 100.0 * ($cpu1 - $cpu0).TotalSeconds / (($wall1 - $wall0) * $cores)
$pp = Get-Process -Id $proc.Id
Write-Output ("cpu while animating: {0:N2} % of one core-equivalent over {1:N1} s ({2} logical cores)" -f (100.0 * ($cpu1 - $cpu0).TotalSeconds / ($wall1 - $wall0)), ($wall1 - $wall0), $cores)
Write-Output ("cpu share of the machine: {0:N2} %" -f $cpuPct)
Write-Output ("memory: working set {0:N1} MiB, private {1:N1} MiB, peak working set {2:N1} MiB" -f ($pp.WorkingSet64 / 1MB), ($pp.PrivateMemorySize64 / 1MB), ($pp.PeakWorkingSet64 / 1MB))

# close button hides to the tray
At 46.0
[void][W]::PostMessage($hwnd, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)  # WM_CLOSE
Start-Sleep -Milliseconds 800
$hiddenAfterClose = -not [W]::IsWindowVisible($hwnd)
Write-Output ("close button hid the window to the tray: {0}" -f $hiddenAfterClose)
$showMsg = [W]::RegisterWindowMessage('MaxApp.Show.v1')
[void][W]::PostMessage($hwnd, $showMsg, [IntPtr]::Zero, [IntPtr]::Zero)
Start-Sleep -Milliseconds 800
Write-Output ("show message brought it back: {0}" -f [W]::IsWindowVisible($hwnd))

# second copy: must exit at once and leave the first window alone
$second = Start-Process -FilePath $Exe -ArgumentList @('--demo', '--log-file', $log, '--startup-dir', $startup) -PassThru
$exited = $second.WaitForExit(8000)
Write-Output ("second copy exited on its own: {0} (exit code {1})" -f $exited, $(if ($exited) { $second.ExitCode } else { 'n/a' }))
Write-Output ("first window still there: {0}" -f ([W]::FindWindow('MaxAppWindow', 'Max') -ne [IntPtr]::Zero))

# Quit (the menu's Quit item is WM_COMMAND 1004): the process must end
[void][W]::PostMessage($hwnd, 0x0111, [IntPtr]::new(1004), [IntPtr]::Zero)
$quitOk = $proc.WaitForExit(25000)
Write-Output ("quit ended the process: {0}" -f $quitOk)
Start-Sleep -Milliseconds 500
$left = @(Get-Process -Name MaxApp -ErrorAction SilentlyContinue)
Write-Output ("MaxApp processes left: {0}" -f $left.Count)

if (Test-Path $log) {
  $lines = Get-Content $log
  $tray = @($lines | Where-Object { $_ -match 'tray icon' })
  Write-Output ("demo log tray lines: " + ($tray -join ' | '))
  Write-Output ("demo log warnings/errors: " + (@($lines | Where-Object { $_ -match '\[(WARN|ERROR)' }).Count))
}
