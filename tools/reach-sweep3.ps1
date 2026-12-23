Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LER3 {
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
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, uint d, IntPtr e);
  public struct RECT { public int L, T, R, B; }
  public static void Down() { mouse_event(0x0002, 0, 0, 0, IntPtr.Zero); }
  public static void Up() { mouse_event(0x0004, 0, 0, 0, IntPtr.Zero); }
  public static void Tap(byte vk) {
    keybd_event(vk, 0, 0, IntPtr.Zero);
    System.Threading.Thread.Sleep(40);
    keybd_event(vk, 0, 2, IntPtr.Zero);
    System.Threading.Thread.Sleep(70);
  }
}
"@

function Find-GameWindow {
  $target = (Get-Process -Name loneecho).Id
  $script:found = New-Object System.Collections.Generic.List[object]
  $cb = [LER3+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LER3]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LER3]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LER3]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LER3+RECT; [void][LER3]::GetWindowRect($h, [ref]$r)
      $c = New-Object LER3+RECT; [void][LER3]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LER3]::EnumWindows($cb, [IntPtr]::Zero)
  return ($script:found | Where-Object { $_.Title -like '*null HMD*' } | Select-Object -First 1)
}

$log = "C:\Users\keith\Downloads\OJBS-OPENCODE\LoneEchoFreecam\build\bin\Release\LEOvrRedirect.log"
function Loads { (Select-String -Path $log -Pattern "LEVELLOAD. Loading level" -ErrorAction SilentlyContinue).Count }

$win = Find-GameWindow
if (-not $win) { "no window"; exit 1 }
[void][LER3]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 600

$bx = $win.L + [int]($win.CW * 0.712)
$by = $win.T + 31 + [int]($win.CH * 0.687)
[void][LER3]::SetCursorPos($bx, $by)
Start-Sleep -Milliseconds 600

$start = Loads
"loads before: $start"

for ($i = 0; $i -lt 110; $i++) { [LER3]::Tap(0x22) }
Start-Sleep -Milliseconds 200

$hit = $false
$reached = 0.0
for ($step = 1; $step -le 50; $step++) {
    [LER3]::Tap(0x21)
    [LER3]::Tap(0x21)
    $reach = 0.10 + 0.10 * $step
    $reached = $reach

    [LER3]::Down()
    Start-Sleep -Milliseconds 260
    [LER3]::Up()
    Start-Sleep -Milliseconds 380

    if ((Loads) -gt $start) { $hit = $true; break }
    if ($step % 5 -eq 0) { "reached $([math]::Round($reach,2)) m" }
}

"last reach: $([math]::Round($reached,2)) m"
"hit: $hit"
"loads after: $(Loads)"

$bmp = New-Object System.Drawing.Bitmap $win.W, $win.Ht
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($win.L, $win.T, 0, 0, $bmp.Size)
$g.Dispose()
$bmp.Save("$env:TEMP\reach3_final.png", [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
