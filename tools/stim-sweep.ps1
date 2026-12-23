Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LESweep {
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
    System.Threading.Thread.Sleep(50);
    keybd_event(vk, 0, 2, IntPtr.Zero);
    System.Threading.Thread.Sleep(90);
  }
}
"@

function Find-GameWindow {
  $target = (Get-Process -Name loneecho).Id
  $script:found = New-Object System.Collections.Generic.List[object]
  $cb = [LESweep+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LESweep]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LESweep]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LESweep]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LESweep+RECT; [void][LESweep]::GetWindowRect($h, [ref]$r)
      $c = New-Object LESweep+RECT; [void][LESweep]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LESweep]::EnumWindows($cb, [IntPtr]::Zero)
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
  for ($py = 0; $py -lt ($a.Height - 1); $py += 4) {
    for ($px = 0; $px -lt ($a.Width - 1); $px += 4) {
      $ca = $a.GetPixel($px, $py); $cb2 = $b.GetPixel($px, $py)
      if ([math]::Abs($ca.R - $cb2.R) -gt 12 -or [math]::Abs($ca.G - $cb2.G) -gt 12 -or [math]::Abs($ca.B - $cb2.B) -gt 12) { $n++ }
    }
  }
  return $n
}

$win = Find-GameWindow
if (-not $win) { "no window"; exit 1 }
[void][LESweep]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 700

$bx = $win.L + [int]($win.CW * 0.712)
$by = $win.T + 31 + [int]($win.CH * 0.687)
[void][LESweep]::SetCursorPos($bx, $by)
Start-Sleep -Milliseconds 800

$names = @("A", "A+touch", "trigger", "A+trigger", "A+pointing", "grip", "all")
$rows = @()

for ($m = 0; $m -lt 7; $m++) {
    if ($m -gt 0) { [LESweep]::Tap(0x78); Start-Sleep -Milliseconds 250 }
    $before = Grab $win
    [LESweep]::Down()
    Start-Sleep -Milliseconds 320
    $held = Grab $win
    [LESweep]::Up()
    Start-Sleep -Milliseconds 900
    $after = Grab $win
    $rows += [pscustomobject]@{
        Mode   = $m
        Stim   = $names[$m]
        Hold   = (DiffCount $before $held)
        After  = (DiffCount $before $after)
    }
    $before.Dispose(); $held.Dispose(); $after.Dispose()
    if ($rows[-1].After -gt 400) { break }
}

$rows | Format-Table -AutoSize

# Leave the last frame on disk so the outcome can be seen.
$final = Grab $win
$final.Save("$env:TEMP\sweep_final.png", [System.Drawing.Imaging.ImageFormat]::Png)
$final.Dispose()
