Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LEReach2 {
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
  $cb = [LEReach2+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LEReach2]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LEReach2]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LEReach2]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LEReach2+RECT; [void][LEReach2]::GetWindowRect($h, [ref]$r)
      $c = New-Object LEReach2+RECT; [void][LEReach2]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LEReach2]::EnumWindows($cb, [IntPtr]::Zero)
  return ($script:found | Where-Object { $_.Title -like '*null HMD*' } | Select-Object -First 1)
}

$log = Join-Path $PSScriptRoot "..\build\bin\Release\LEOvrRedirect.log"
$log = [System.IO.Path]::GetFullPath($log)

function LevelLoads {
    if (-not (Test-Path $log)) { return 0 }
    return (Select-String -Path $log -Pattern "LEVELLOAD. Loading level" -ErrorAction SilentlyContinue).Count
}

$win = Find-GameWindow
if (-not $win) { "no window"; exit 1 }
[void][LEReach2]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 700

$bx = $win.L + [int]($win.CW * 0.712)
$by = $win.T + 31 + [int]($win.CH * 0.687)
[void][LEReach2]::SetCursorPos($bx, $by)
Start-Sleep -Milliseconds 600

$startLoads = LevelLoads
"level loads before: $startLoads"

# Bottom of the clamp (0.10 m), then step up 0.05 m at a time.
for ($i = 0; $i -lt 44; $i++) { [LEReach2]::Tap(0x22) }
Start-Sleep -Milliseconds 300

$rows = @()
$hit = $false

for ($step = 0; $step -lt 42; $step++) {
    [LEReach2]::Tap(0x21)
    $reach = 0.10 + 0.05 * ($step + 1)

    [LEReach2]::Down()
    Start-Sleep -Milliseconds 300
    [LEReach2]::Up()
    Start-Sleep -Milliseconds 450

    $loads = LevelLoads
    $rows += [pscustomobject]@{ Reach = [math]::Round($reach, 2); Loads = $loads }
    if ($loads -gt $startLoads) { $hit = $true; break }
}

$rows | Where-Object { $_.Reach -lt 0.6 -or $_.Loads -ne $startLoads } | Format-Table -AutoSize
"traversed up to reach $($rows[-1].Reach) m"
"hit: $hit"
"level loads after: $(LevelLoads)"

Add-Type -AssemblyName System.Drawing
$bmp = New-Object System.Drawing.Bitmap $win.W, $win.Ht
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($win.L, $win.T, 0, 0, $bmp.Size)
$g.Dispose()
$bmp.Save("$env:TEMP\reach2_final.png", [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
