Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LEClick2 {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, uint data, IntPtr extra);
  public struct RECT { public int L, T, R, B; }
  public static void Down() { mouse_event(0x0002, 0, 0, 0, IntPtr.Zero); }
  public static void Up() { mouse_event(0x0004, 0, 0, 0, IntPtr.Zero); }
}
"@

function Find-GameWindow {
  $target = (Get-Process -Name loneecho).Id
  $script:found = New-Object System.Collections.Generic.List[object]
  $cb = [LEClick2+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LEClick2]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LEClick2]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LEClick2]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LEClick2+RECT; [void][LEClick2]::GetWindowRect($h, [ref]$r)
      $c = New-Object LEClick2+RECT; [void][LEClick2]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LEClick2]::EnumWindows($cb, [IntPtr]::Zero)
  return ($script:found | Where-Object { $_.Title -like '*null HMD*' } | Select-Object -First 1)
}

function Grab($win, $path) {
  $bmp = New-Object System.Drawing.Bitmap $win.W, $win.Ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($win.L, $win.T, 0, 0, $bmp.Size)
  $g.Dispose()
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
  return $bmp
}

function DiffCount($a, $b, $x, $y, $w, $h) {
  $n = 0
  for ($py = $y; $py -lt ($y + $h); $py += 2) {
    for ($px = $x; $px -lt ($x + $w); $px += 2) {
      $ca = $a.GetPixel($px, $py); $cb2 = $b.GetPixel($px, $py)
      if ([math]::Abs($ca.R - $cb2.R) -gt 8 -or [math]::Abs($ca.G - $cb2.G) -gt 8 -or [math]::Abs($ca.B - $cb2.B) -gt 8) { $n++ }
    }
  }
  return $n
}

$win = Find-GameWindow
if (-not $win) { "no window"; exit 1 }
[void][LEClick2]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 600

$btn = @{ X = $win.L + [int]($win.CW * 0.712); Y = $win.T + 31 + [int]($win.CH * 0.687) }
$away = @{ X = $win.L + [int]($win.CW * 0.70); Y = $win.T + 31 + [int]($win.CH * 0.30) }

[void][LEClick2]::SetCursorPos($away.X, $away.Y)
Start-Sleep -Milliseconds 900
$off = Grab $win "$env:TEMP\c_off.png"

[void][LEClick2]::SetCursorPos($btn.X, $btn.Y)
Start-Sleep -Milliseconds 900
$hover = Grab $win "$env:TEMP\c_hover.png"

[LEClick2]::Down()
Start-Sleep -Milliseconds 260
$hold = Grab $win "$env:TEMP\c_hold.png"
[LEClick2]::Up()
Start-Sleep -Milliseconds 900
$after = Grab $win "$env:TEMP\c_after.png"

$r = @{ X = 250; Y = 930; W = 150; H = 100 }
"hover vs off   : $(DiffCount $off $hover $r.X $r.Y $r.W $r.H)"
"hold  vs hover : $(DiffCount $hover $hold $r.X $r.Y $r.W $r.H)"
"after vs hover : $(DiffCount $hover $after $r.X $r.Y $r.W $r.H)"
"whole after/off: $(DiffCount $off $after 0 0 ($win.W-1) ($win.Ht-1))"
$off.Dispose(); $hover.Dispose(); $hold.Dispose(); $after.Dispose()
