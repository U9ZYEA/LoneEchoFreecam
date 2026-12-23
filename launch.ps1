<#
    LEFreecam launcher.

    Starts Lone Echo through Virtual Desktop when it is installed, waits for the
    engine to say whether the runtime gave it a headset, and only then injects
    the freecam. The Meta/Oculus client does not have to be open -- VD ships its
    own Oculus runtime and presents the headset to the game itself.

    Usage
        .\launch.ps1                 launch through VD, inject when the session is up
        .\launch.ps1 -Direct         skip VD, use whatever runtime the game finds
        .\launch.ps1 -NoInject       launch and report only

    Dead end, recorded so it is not retried: dropping
    VirtualDesktop.LibOVRRT64_1.dll next to loneecho.exe as LibOVRRT64_1.dll does
    not work on its own. The shim needs the streamer process to talk to; loaded
    standalone the engine logs "Failed to initialize OVR library" and stops.
#>

[CmdletBinding()]
param(
    [string]$GameExe = 'C:\Games\Lone Echo\bin\win7\loneecho.exe',
    [string]$ModDll,
    [string]$InjectorExe,
    [switch]$Direct,
    [switch]$NoInject
)

$ErrorActionPreference = 'Stop'

$scriptDir = $PSScriptRoot
$releaseDir = Join-Path $scriptDir 'build\bin\Release'
if (-not $ModDll) { $ModDll = Join-Path $releaseDir 'LEFreecam.dll' }
if (-not $InjectorExe) { $InjectorExe = Join-Path $releaseDir 'LEFreecamInject.exe' }

$gameDir = Split-Path $GameExe -Parent
$gameRoot = Split-Path (Split-Path $gameDir -Parent) -Parent
$logDir = Join-Path $gameRoot '_local\r14logs'
$vdStreamer = 'C:\Program Files\Virtual Desktop Streamer\VirtualDesktop.Streamer.exe'

function Say([string]$text) { Write-Host $text }

# Logs that existed before this launch. The engine appends one file per run, so
# anything in this set is a previous session and its verdict must not be read as
# the current one.
$script:baselineLogs = @()
function Set-BaselineLogs {
    if (Test-Path $logDir) {
        $script:baselineLogs = @(Get-ChildItem -LiteralPath $logDir -Filter '*.log' |
            Select-Object -ExpandProperty FullName)
    }
}

function Get-NewestLog {
    if (-not (Test-Path $logDir)) { return $null }
    Get-ChildItem -LiteralPath $logDir -Filter '*.log' |
        Where-Object { $script:baselineLogs -notcontains $_.FullName } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
}

function Test-Verdict($logFile) {
    if ($null -eq $logFile) { return $null }
    # The log names carry [r14] in them, which Test-Path reads as a wildcard
    # character class and answers "no such file" for a file that is right there.
    if (-not [System.IO.File]::Exists($logFile.FullName)) { return $null }
    $text = Get-Content -LiteralPath $logFile.FullName -Raw
    if (-not $text) { return $null }
    if ($text -match 'Successfully initialized OVR session') { return 'ok' }
    if ($text -match 'Failed to initialize OVR library') { return 'nolib' }
    if ($text -match 'No HMD attached|ovrError_NoHmd|Failed to create OVR session') { return 'nohmd' }
    if ($text -match 'Failed to initialize OVR') { return 'failed' }
    return 'pending'
}

function Explain([string]$verdict) {
    Say ''
    Say 'RUNTIME DID NOT HAND OVER A HEADSET'
    switch ($verdict) {
        'nohmd' {
            Say '  ovr_Create said: no HMD attached.'
        }
        'nolib' {
            Say '  the runtime library refused to initialise -- wrong or mismatched LibOVRRT64_1.dll.'
        }
        default {
            Say '  the engine stopped during VR init; see the log below.'
        }
    }
    Say ''
    Say '  This is not entitlement and not the Meta app. The runtime the game loaded has no'
    Say '  headset registered against it. What supplies one, from least to most effort:'
    Say ''
    Say '    1. Headset powered on, Virtual Desktop connected and streaming, then this script'
    Say '       with no switches -- VD hands the game an HMD through its own runtime.'
    Say '    2. Meta Link / Air Link active, then .\launch.ps1 -Direct'
    Say '    3. Open the Meta app once so OVRServer holds a device, then .\launch.ps1 -Direct'
    Say ''
    Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.FriendlyName -match 'Oculus|Meta|Virtual Desktop|Quest|Rift' } |
        Select-Object Status, FriendlyName | Format-Table -AutoSize | Out-String | Write-Host
    $log = Get-NewestLog
    if ($log) {
        Say "engine log: $($log.FullName)"
        Select-String -LiteralPath $log.FullName -Pattern 'Failed|No HMD|ovrError|ovr_Create|Successfully' |
            Select-Object -Last 6 | ForEach-Object { Say "  $($_.Line)" }
    }
}

# ------------------------------------------------------------------- preflight

if (-not (Test-Path $GameExe)) { throw "game not found: $GameExe" }
if (-not $NoInject) {
    if (-not (Test-Path $ModDll)) { throw "mod not built: $ModDll" }
    if (-not (Test-Path $InjectorExe)) { throw "injector not built: $InjectorExe" }
}

Get-Process -Name 'LEFreecamInject' -ErrorAction SilentlyContinue |
    ForEach-Object { $_.Kill(); Say 'cleared a waiting injector from a previous run' }

# --------------------------------------------------------------------- launch

$alreadyRunning = Get-Process -Name 'loneecho' -ErrorAction SilentlyContinue | Select-Object -First 1
if ($alreadyRunning) {
    Say "Lone Echo already running (pid $($alreadyRunning.Id))"
} else {
    Set-BaselineLogs
    if ((-not $Direct) -and (Test-Path $vdStreamer)) {
        Say 'launching through Virtual Desktop'
        Start-Process -FilePath $vdStreamer -ArgumentList "`"$GameExe`"" -WorkingDirectory $gameDir
    } else {
        Say 'launching directly on whatever runtime the game resolves'
        Start-Process -FilePath $GameExe -WorkingDirectory $gameDir
    }

    $deadline = (Get-Date).AddSeconds(90)
    while (-not (Get-Process -Name 'loneecho' -ErrorAction SilentlyContinue) -and (Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 500
    }
    if (-not (Get-Process -Name 'loneecho' -ErrorAction SilentlyContinue)) {
        throw 'the game never started -- check that Virtual Desktop is streaming, or use -Direct'
    }
    Say 'process up, waiting for the session verdict'
}

# --------------------------------------------------------------------- verdict

# The engine writes one of two lines within a couple of seconds of starting. Poll
# for either rather than guessing with a sleep: injecting before the runtime is up
# wastes the freecam's own wait, and injecting after a failed init is pointless.
$verdict = $null
$genericSince = $null
$watching = $null
$deadline = (Get-Date).AddSeconds(60)
while (-not $verdict -and (Get-Date) -lt $deadline) {
    $current = Get-NewestLog
    if ($current -and $watching -ne $current.FullName) {
        $watching = $current.FullName
        Say "watching $($current.Name)"
    }
    $seen = Test-Verdict $current
    if ($seen -eq 'ok' -or $seen -eq 'nohmd' -or $seen -eq 'nolib') {
        $verdict = $seen
        break
    }
    if ($seen -eq 'failed') {
        # The engine writes the generic failure line first and the specific
        # reason a beat later. Wait for the reason before deciding.
        if ($null -eq $genericSince) { $genericSince = Get-Date }
        if (((Get-Date) - $genericSince).TotalSeconds -gt 2) {
            $verdict = Test-Verdict (Get-NewestLog)
            if ($verdict -eq 'failed' -or $null -eq $verdict) { $verdict = 'failed' }
        }
    }
    if (-not $verdict) { Start-Sleep -Milliseconds 400 }
}

if ($verdict -ne 'ok') {
    Explain $verdict
    exit 1
}

Say 'VR session live'

if ($NoInject) {
    Say 'not injecting'
    return
}

# ---------------------------------------------------------------- inject + tail

Say 'injecting'
& $InjectorExe 'loneecho.exe' $ModDll
if ($LASTEXITCODE -ne 0) { throw "injection failed with exit code $LASTEXITCODE" }

Start-Sleep -Seconds 4
$modLog = Join-Path (Split-Path $ModDll -Parent) 'LEFreecam.log'
if (Test-Path $modLog) {
    Say ''
    Say '--- LEFreecam.log ---'
    Get-Content -LiteralPath $modLog | ForEach-Object { Say $_ }
} else {
    Say "no mod log yet at $modLog"
}
