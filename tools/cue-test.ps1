Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class LEPos {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  public struct RECT { public int L, T, R, B; }
}
"@

function Find-GameWindow {
  $target = (Get-Process -Name loneecho).Id
  $script:found = New-Object System.Collections.Generic.List[object]
  $cb = [LEPos+EnumProc]{
    param($h, $l)
    $owner = 0
    [void][LEPos]::GetWindowThreadProcessId($h, [ref]$owner)
    if ($owner -eq $target -and [LEPos]::IsWindowVisible($h)) {
      $sb = New-Object System.Text.StringBuilder 256
      [void][LEPos]::GetWindowTextW($h, $sb, 256)
      $r = New-Object LEPos+RECT; [void][LEPos]::GetWindowRect($h, [ref]$r)
      $c = New-Object LEPos+RECT; [void][LEPos]::GetClientRect($h, [ref]$c)
      $script:found.Add([pscustomobject]@{ H=$h; L=$r.L; T=$r.T; W=($r.R-$r.L); Ht=($r.B-$r.T); CW=$c.R; CH=$c.B; Title=$sb.ToString() })
    }
    return $true
  }
  [void][LEPos]::EnumWindows($cb, [IntPtr]::Zero)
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
[void][LEPos]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 700

# Far left of the right-eye panel, well away from the buttons.
[void][LEPos]::SetCursorPos(($win.L + [int]($win.CW * 0.60)), ($win.T + 31 + [int]($win.CH * 0.30)))
Start-Sleep -Milliseconds 900
Grab $win "$env:TEMP\p_left.png"

# Back onto the SINGLEPLAYER button.
[void][LEPos]::SetCursorPos(($win.L + [int]($win.CW * 0.712)), ($win.T + 31 + [int]($win.CH * 0.687)))
Start-Sleep -Milliseconds 900
Grab $win "$env:TEMP\p_btn.png"

"saved p_left.png / p_btn.png"
