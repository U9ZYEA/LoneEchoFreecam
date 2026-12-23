Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class Sweep {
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
    System.Threading.Thread.Sleep(40);
    keybd_event(vk, 0, 2, IntPtr.Zero);
    System.Threading.Thread.Sleep(60);
  }
}
"@

$target = (Get-Process -Name loneecho).Id
$script:found = New-Object System.Collections.Generic.List[object]
$cb = [Sweep+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][Sweep]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [Sweep]::IsWindowVisible($h)) {
        $sb = New-Object System.Text.StringBuilder 256
        [void][Sweep]::GetWindowTextW($h, $sb, 256)
        $r = New-Object Sweep+RECT
        [void][Sweep]::GetWindowRect($h, [ref]$r)
        $c = New-Object Sweep+RECT
        [void][Sweep]::GetClientRect($h, [ref]$c)
        $script:found.Add([pscustomobject]@{ H = $h; L = $r.L; T = $r.T; W = ($r.R - $r.L); Ht = ($r.B - $r.T); CW = $c.R; CH = $c.B; Title = $sb.ToString() })
    }
    return $true
}
[void][Sweep]::EnumWindows($cb, [IntPtr]::Zero)
$p = ($script:found | Where-Object { $_.Title -like '*null HMD*' } | Select-Object -First 1)
if (-not $p) { "no presenter window"; exit 1 }
[void][Sweep]::SetForegroundWindow($p.H)
Start-Sleep -Milliseconds 500

# Cursor onto the SINGLEPLAYER button in the right eye of the mirror.
$bx = $p.L + [int]($p.CW * 0.712)
$by = $p.T + 31 + [int]($p.CH * 0.687)
[void][Sweep]::SetCursorPos($bx, $by)
Start-Sleep -Milliseconds 400

$titleBar = 31
$region = @{ X = 285; Y = 950; W = 78; H = 46 }

function Sample {
    $bmp = New-Object System.Drawing.Bitmap $p.W, $p.Ht
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($p.L, $p.T, 0, 0, $bmp.Size)
    $g.Dispose()
    $sum = 0.0; $n = 0
    for ($y = $region.Y; $y -lt ($region.Y + $region.H); $y += 4) {
        for ($x = $region.X; $x -lt ($region.X + $region.W); $x += 4) {
            $c = $bmp.GetPixel($x, $y)
            $sum += (0.299 * $c.R + 0.587 * $c.G + 0.114 * $c.B)
            $n++
        }
    }
    $bmp.Dispose()
    if ($n -eq 0) { return 0 }
    return $sum / $n
}

$reach = 1.00
$rows = @()
function Record([string]$tag) {
    $lum = Sample
    $script:rows += [pscustomobject]@{ Reach = $script:reach; Lum = [math]::Round($lum, 2); Tag = $tag }
}

Record "start"
# Walk down to 0.30, then back up to 1.60.
for ($i = 0; $i -lt 14; $i++) { [Sweep]::Tap(0x22); $script:reach = [math]::Round($script:reach - 0.05, 2); Start-Sleep -Milliseconds 120; Record "down" }
for ($i = 0; $i -lt 26; $i++) { [Sweep]::Tap(0x21); $script:reach = [math]::Round($script:reach + 0.05, 2); Start-Sleep -Milliseconds 120; Record "up" }

$rows | Format-Table -AutoSize
"--- freecam log ---"
Get-Content LENullOvr.log | Select-Object -Last 6
