Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LEGaze {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, uint d, IntPtr e);
  public struct RECT { public int L, T, R, B; }
  public static void Move(int dx, int dy) { mouse_event(0x0001, dx, dy, 0, IntPtr.Zero); }
}
"@

function Find-GameWindow {
  $target = (Get-Process -Name loneecho).Id
  $script:found = New-Object System.Collections.Generic.List[object]
  $cb = [LEGaze+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LEGaze]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LEGaze]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LEGaze]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LEGaze+RECT; [void][LEGaze]::GetWindowRect($h, [ref]$r)
      $c = New-Object LEGaze+RECT; [void][LEGaze]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LEGaze]::EnumWindows($cb, [IntPtr]::Zero)
  return ($script:found | Where-Object { $_.Title -like '*null HMD*' } | Select-Object -First 1)
}

$log = "C:\Users\keith\Downloads\OJBS-OPENCODE\LoneEchoFreecam\build\bin\Release\LEOvrRedirect.log"
function Loads { (Select-String -Path $log -Pattern "LEVELLOAD. Loading level" -ErrorAction SilentlyContinue).Count }

$win = Find-GameWindow
if (-not $win) { "no window"; exit 1 }
[void][LEGaze]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 600

$cx = $win.L + [int]($win.CW / 2)
$cy = $win.T + 31 + [int]($win.CH / 2)
[void][LEGaze]::SetCursorPos($cx, $cy)
Start-Sleep -Milliseconds 400

$start = Loads
"loads before: $start"

# Pitch the freecam down in steps with a right-drag, clicking after each step.
foreach ($pitchPx in @(120, 160, 200, 240, 280, 320, 380, 450)) {
    [void][LEGaze]::SetCursorPos($cx, $cy)
    Start-Sleep -Milliseconds 200
    [LEGaze]::mouse_event(0x0008, 0, 0, 0, [IntPtr]::Zero)   # right down
    Start-Sleep -Milliseconds 120
    for ($i = 0; $i -lt 8; $i++) {
        [LEGaze]::Move(0, [int]($pitchPx / 8))
        Start-Sleep -Milliseconds 45
    }
    [LEGaze]::mouse_event(0x0010, 0, 0, 0, [IntPtr]::Zero)   # right up
    Start-Sleep -Milliseconds 400

    [LEGaze]::mouse_event(0x0002, 0, 0, 0, [IntPtr]::Zero)
    Start-Sleep -Milliseconds 250
    [LEGaze]::mouse_event(0x0004, 0, 0, 0, [IntPtr]::Zero)
    Start-Sleep -Milliseconds 700

    $n = Loads
    "pitch +$pitchPx px -> loads $n"
    if ($n -gt $start) { "SELECTED"; break }
}

$bmp = New-Object System.Drawing.Bitmap $win.W, $win.Ht
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($win.L, $win.T, 0, 0, $bmp.Size)
$g.Dispose()
$bmp.Save("$env:TEMP\gaze_final.png", [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
