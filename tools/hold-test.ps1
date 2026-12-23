Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LEHold {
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
  $cb = [LEHold+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LEHold]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LEHold]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LEHold]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LEHold+RECT; [void][LEHold]::GetWindowRect($h, [ref]$r)
      $c = New-Object LEHold+RECT; [void][LEHold]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LEHold]::EnumWindows($cb, [IntPtr]::Zero)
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
[void][LEHold]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 700

$bx = $win.L + [int]($win.CW * 0.712)
$by = $win.T + 31 + [int]($win.CH * 0.687)
[void][LEHold]::SetCursorPos($bx, $by)
Start-Sleep -Milliseconds 900
$idle = Grab $win "$env:TEMP\h_idle.png"

[LEHold]::Down()
Start-Sleep -Milliseconds 600
$held = Grab $win "$env:TEMP\h_held.png"
[LEHold]::Up()
Start-Sleep -Milliseconds 800
$released = Grab $win "$env:TEMP\h_rel.png"

# Right-eye panel area: the SINGLEPLAYER / MULTIPLAYER buttons.
$btn = @{ X = 250; Y = 900; W = 180; H = 120 }
# Hand mesh sits low-left of that panel.
$hand = @{ X = 240; Y = 960; W = 260; H = 260 }

"button idle->held  : $(DiffCount $idle $held $btn.X $btn.Y $btn.W $btn.H)"
"button idle->rel   : $(DiffCount $idle $released $btn.X $btn.Y $btn.W $btn.H)"
"hand   idle->held  : $(DiffCount $idle $held $hand.X $hand.Y $hand.W $hand.H)"
$idle.Dispose(); $held.Dispose(); $released.Dispose()
