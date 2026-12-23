Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LEReach {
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
  [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, uint data, IntPtr extra);
  public struct RECT { public int L, T, R, B; }
  public static void Down() { mouse_event(0x0002, 0, 0, 0, IntPtr.Zero); }
  public static void Up() { mouse_event(0x0004, 0, 0, 0, IntPtr.Zero); }
  public static void Tap(byte vk) {
    keybd_event(vk, 0, 0, IntPtr.Zero);
    System.Threading.Thread.Sleep(45);
    keybd_event(vk, 0, 2, IntPtr.Zero);
    System.Threading.Thread.Sleep(85);
  }
}
"@

function Find-GameWindow {
  $target = (Get-Process -Name loneecho).Id
  $script:found = New-Object System.Collections.Generic.List[object]
  $cb = [LEReach+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LEReach]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LEReach]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LEReach]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LEReach+RECT; [void][LEReach]::GetWindowRect($h, [ref]$r)
      $c = New-Object LEReach+RECT; [void][LEReach]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LEReach]::EnumWindows($cb, [IntPtr]::Zero)
  return ($script:found | Where-Object { $_.Title -like '*null HMD*' } | Select-Object -First 1)
}

function Grab($win) {
  $bmp = New-Object System.Drawing.Bitmap $win.W, $win.Ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($win.L, $win.T, 0, 0, $bmp.Size)
  $g.Dispose()
  return $bmp
}

function DiffCount($a, $b) {
  $n = 0
  for ($py = 0; $py -lt ($a.Height - 1); $py += 5) {
    for ($px = 0; $px -lt ($a.Width - 1); $px += 5) {
      $ca = $a.GetPixel($px, $py); $cb2 = $b.GetPixel($px, $py)
      if ([math]::Abs($ca.R - $cb2.R) -gt 16 -or [math]::Abs($ca.G - $cb2.G) -gt 16 -or [math]::Abs($ca.B - $cb2.B) -gt 16) { $n++ }
    }
  }
  return $n
}

$win = Find-GameWindow
if (-not $win) { "no window"; exit 1 }
[void][LEReach]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 700

$bx = $win.L + [int]($win.CW * 0.712)
$by = $win.T + 31 + [int]($win.CH * 0.687)
[void][LEReach]::SetCursorPos($bx, $by)
Start-Sleep -Milliseconds 600

# Drive reach to the bottom of its clamp (0.10 m) so every run starts from a known point.
for ($i = 0; $i -lt 24; $i++) { [LEReach]::Tap(0x22) }
Start-Sleep -Milliseconds 400

$baseline = Grab $win
$rows = @()
$hit = $false

for ($step = 0; $step -lt 40; $step++) {
    [LEReach]::Tap(0x21)          # +0.05 m
    $reach = 0.10 + 0.05 * ($step + 1)
    Start-Sleep -Milliseconds 120

    [LEReach]::Down()
    Start-Sleep -Milliseconds 300
    [LEReach]::Up()
    Start-Sleep -Milliseconds 500

    $snap = Grab $win
    $delta = DiffCount $baseline $snap
    $snap.Dispose()
    $rows += [pscustomobject]@{ Reach = [math]::Round($reach, 2); Delta = $delta }
    if ($delta -gt 900) { $hit = $true; break }
}

$rows | Format-Table -AutoSize
"hit at reach: $(if ($hit) { $rows[-1].Reach } else { 'none' })"

$final = Grab $win
$final.Save("$env:TEMP\reach_final.png", [System.Drawing.Imaging.ImageFormat]::Png)
$final.Dispose()
