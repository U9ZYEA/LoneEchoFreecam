Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LESize {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, IntPtr extra);
  public struct RECT { public int L, T, R, B; }
  public static void Tap(byte vk) {
    keybd_event(vk, 0, 0, IntPtr.Zero);
    System.Threading.Thread.Sleep(45);
    keybd_event(vk, 0, 2, IntPtr.Zero);
    System.Threading.Thread.Sleep(75);
  }
}
"@

function Find-GameWindow {
  $target = (Get-Process -Name loneecho).Id
  $script:found = New-Object System.Collections.Generic.List[object]
  $cb = [LESize+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LESize]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LESize]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LESize]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LESize+RECT; [void][LESize]::GetWindowRect($h, [ref]$r)
      $c = New-Object LESize+RECT; [void][LESize]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LESize]::EnumWindows($cb, [IntPtr]::Zero)
  return ($script:found | Where-Object { $_.Title -like '*null HMD*' } | Select-Object -First 1)
}

function Grab($win, $path) {
  $bmp = New-Object System.Drawing.Bitmap $win.W, $win.Ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($win.L, $win.T, 0, 0, $bmp.Size)
  $g.Dispose()
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
  $bmp.Dispose()
}

$win = Find-GameWindow
if (-not $win) { "no window"; exit 1 }
[void][LESize]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 600

# Same cursor direction for every shot: dead centre-right of the right-eye panel.
[void][LESize]::SetCursorPos(($win.L + [int]($win.CW * 0.712)), ($win.T + 31 + [int]($win.CH * 0.687)))
Start-Sleep -Milliseconds 700

# Bottom clamp.
for ($i = 0; $i -lt 110; $i++) { [LESize]::Tap(0x22) }
Start-Sleep -Milliseconds 400
Grab $win "$env:TEMP\size_010.png"

# 0.30 m
for ($i = 0; $i -lt 4; $i++) { [LESize]::Tap(0x21) }
Start-Sleep -Milliseconds 400
Grab $win "$env:TEMP\size_030.png"

# 1.00 m
for ($i = 0; $i -lt 14; $i++) { [LESize]::Tap(0x21) }
Start-Sleep -Milliseconds 400
Grab $win "$env:TEMP\size_100.png"

# 3.00 m
for ($i = 0; $i -lt 40; $i++) { [LESize]::Tap(0x21) }
Start-Sleep -Milliseconds 400
Grab $win "$env:TEMP\size_300.png"

# 5.00 m
for ($i = 0; $i -lt 40; $i++) { [LESize]::Tap(0x21) }
Start-Sleep -Milliseconds 400
Grab $win "$env:TEMP\size_500.png"

Get-Content "C:\Users\keith\Downloads\OJBS-OPENCODE\LoneEchoFreecam\build\bin\Release\LENullOvr.log" | Select-String -Pattern "pointer reach" | Select-Object -Last 3
"saved size shots"
