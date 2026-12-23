Add-Type -AssemblyName System.Drawing
Add-Type -Path "C:\Users\keith\Downloads\OJBS-OPENCODE\LoneEchoFreecam\tools\LEStick.cs"

function Grab($win, $name) {
  $bmp = New-Object System.Drawing.Bitmap $win.W, $win.Ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($win.L, $win.T, 0, 0, $bmp.Size)
  $g.Dispose()
  $path = Join-Path $env:TEMP $name
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
  $bmp.Dispose()
  return $path
}

$log = "C:\Users\keith\Downloads\OJBS-OPENCODE\LoneEchoFreecam\build\bin\Release\LEOvrRedirect.log"
function Loads { (Select-String -Path $log -Pattern "LEVELLOAD. Loading level" -ErrorAction SilentlyContinue).Count }

$pidGame = (Get-Process -Name loneecho).Id
$win = [LEStick]::FindWindow($pidGame, "null HMD")
if (-not $win) { "no window"; exit 1 }
[void][LEStick]::SetForegroundWindow($win.H)
Start-Sleep -Milliseconds 800

[void](Grab $win "stick_a.png")
Start-Sleep -Milliseconds 250

[LEStick]::Down(0x28)
Start-Sleep -Milliseconds 1200
[LEStick]::Up(0x28)
Start-Sleep -Milliseconds 700
[void](Grab $win "stick_b.png")

[LEStick]::Down(0x26)
Start-Sleep -Milliseconds 1200
[LEStick]::Up(0x26)
Start-Sleep -Milliseconds 700
[void](Grab $win "stick_c.png")

"before: $(Loads)"
[LEStick]::Tap(0x0D)
Start-Sleep -Milliseconds 2500
"after enter: $(Loads)"
[void](Grab $win "stick_d.png")
"saved"
