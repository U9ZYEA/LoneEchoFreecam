# Reads a RAD BugSplat minidump and prints the fault plus a stack walk.
#
# The game writes a dump and exits with code 1 without ever reaching our vectored
# handler, so the dump is the only witness: it carries the exception record, the
# faulting thread's register set, and the stack bytes needed to unwind. Frame pointers
# are intact in this build, so the chain is enough -- no PDB, no symbols, just
# module+offset, which is what a crash report needs to point at a place in the code.
#
#     .\read-dump.ps1 <dump.dmp> [maxFrames]

param(
    [Parameter(Mandatory = $true)][string]$Path,
    [int]$MaxFrames = 24
)

$bytes = [System.IO.File]::ReadAllBytes($Path)
if ([System.Text.Encoding]::ASCII.GetString($bytes, 0, 4) -ne 'MDMP') {
    throw "not a minidump: $Path"
}

function U16([long]$o) { [BitConverter]::ToUInt16($bytes, $o) }
function U32([long]$o) { [BitConverter]::ToUInt32($bytes, $o) }
function U64([long]$o) { [BitConverter]::ToUInt64($bytes, $o) }

$streamCount = [int](U32 8)
$streamDir = [int](U32 12)

# Keys are Int32: a Hashtable keyed by UInt32 will not hash-match an Int32 literal.
$streams = @{}
for ($i = 0; $i -lt $streamCount; ++$i) {
    $entry = $streamDir + ($i * 12)
    $streams[[int](U32 $entry)] = [int](U32 ($entry + 8))
}

# ---------------------------------------------------------------- module table
$modules = @()
if ($streams.ContainsKey(4)) {
    $base = $streams[4]
    $count = [int](U32 $base)
    for ($i = 0; $i -lt $count; ++$i) {
        $entry = $base + 4 + ($i * 108)
        $imageBase = U64 $entry
        $imageSize = U32 ($entry + 8)
        $nameRva = [int](U32 ($entry + 20))
        $length = [int](U32 $nameRva)
        $name = [System.Text.Encoding]::Unicode.GetString($bytes, $nameRva + 4, $length)
        $modules += [pscustomobject]@{
            Base = $imageBase
            End  = $imageBase + $imageSize
            Name = Split-Path $name -Leaf
        }
    }
}

function Describe([UInt64]$address) {
    if ($address -eq 0) { return '(null)' }
    foreach ($module in $modules) {
        if ($address -ge $module.Base -and $address -lt $module.End) {
            return ('{0}+0x{1:X}' -f $module.Name, ($address - $module.Base))
        }
    }
    return ('0x{0:X} (no module)' -f $address)
}

# ---------------------------------------------------------------- memory ranges
$ranges = @()
if ($streams.ContainsKey(5)) {
    $base = $streams[5]
    $count = [int](U32 $base)
    for ($i = 0; $i -lt $count; ++$i) {
        $entry = $base + 4 + ($i * 16)
        $ranges += [pscustomobject]@{
            Start = U64 $entry
            Size  = [int](U32 ($entry + 8))
            Rva   = [int](U32 ($entry + 12))
        }
    }
}
if ($streams.ContainsKey(9)) {
    $base = $streams[9]
    $count = [int](U64 $base)
    $rva = [int](U64 ($base + 8))
    for ($i = 0; $i -lt $count; ++$i) {
        $entry = $base + 16 + ($i * 16)
        $start = U64 $entry
        $size = [int](U64 ($entry + 8))
        $ranges += [pscustomobject]@{ Start = $start; Size = $size; Rva = $rva }
        $rva += $size
    }
}

function Read-Mem([UInt64]$address, [int]$length) {
    foreach ($range in $ranges) {
        if ($address -ge $range.Start -and ($address + $length) -le ($range.Start + $range.Size)) {
            $out = New-Object byte[] $length
            [Array]::Copy($bytes, $range.Rva + [int]($address - $range.Start), $out, 0, $length)
            return $out
        }
    }
    return $null
}

function Read-Qword([UInt64]$address) {
    $raw = Read-Mem $address 8
    if ($null -eq $raw) { return $null }
    return [BitConverter]::ToUInt64($raw, 0)
}

# ---------------------------------------------------------------- exception
if (-not $streams.ContainsKey(6)) {
    Write-Output 'no exception stream in this dump'
    return
}

$ex = $streams[6]
$threadId = U32 $ex
$code = U32 ($ex + 8)
$address = U64 ($ex + 24)
$contextSize = [int](U32 ($ex + 160))
$contextRva = [int](U32 ($ex + 164))

Write-Output ('thread:    0x{0:X}' -f $threadId)
Write-Output ('exception: 0x{0:X8}' -f $code)
Write-Output ('address:   0x{0:X}  {1}' -f $address, (Describe $address))

if ($contextSize -eq 0 -or ($contextRva + 0x100) -gt $bytes.Length) {
    Write-Output 'no thread context in this dump'
    return
}

# x64 CONTEXT: Rsp at 0x98, Rbp at 0xA0, Rip at 0xF8.
$csp = [BitConverter]::ToUInt64($bytes, $contextRva + 0x98)
$cbp = [BitConverter]::ToUInt64($bytes, $contextRva + 0xA0)
$crip = [BitConverter]::ToUInt64($bytes, $contextRva + 0xF8)
Write-Output ('registers: rip=0x{0:X}  rsp=0x{1:X}  rbp=0x{2:X}' -f $crip, $csp, $cbp)
Write-Output ''
Write-Output 'stack:'

Write-Output ('  {0}' -f (Describe $crip))
$frame = $cbp
for ($i = 0; $i -lt $MaxFrames; ++$i) {
    if ($frame -eq 0) { break }
    $next = Read-Qword $frame
    $ret = Read-Qword ($frame + 8)
    if ($null -eq $next -or $null -eq $ret) { break }
    if ($ret -eq 0) { break }
    Write-Output ('  {0}' -f (Describe $ret))
    if ($next -le $frame) { break }
    $frame = $next
}
