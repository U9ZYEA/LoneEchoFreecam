param(
    [Parameter(Mandatory=$true)][string]$Path,
    [Parameter(Mandatory=$true)][string]$Export,
    [int]$Count = 32
)

# Minimal PE reader: resolve an export name to bytes on disk, following
# forwarders, so we can see the exact prologue the detour engine has to decode.

$ErrorActionPreference = 'Stop'

function Read-Target([string]$file, [string]$name) {
    $bytes = [System.IO.File]::ReadAllBytes($file)

    $e_lfanew = [BitConverter]::ToInt32($bytes, 0x3C)
    if ([BitConverter]::ToUInt32($bytes, $e_lfanew) -ne 0x00004550) { throw "not a PE: $file" }

    $coff       = $e_lfanew + 4
    $numSec     = [BitConverter]::ToUInt16($bytes, $coff + 2)
    $sizeOpt    = [BitConverter]::ToUInt16($bytes, $coff + 16)
    $opt        = $e_lfanew + 24
    $magic      = [BitConverter]::ToUInt16($bytes, $opt)
    $is64       = ($magic -eq 0x20B)
    $ddOff      = if ($is64) { $opt + 112 } else { $opt + 96 }
    $exportRva  = [BitConverter]::ToUInt32($bytes, $ddOff + 0)
    $exportSize = [BitConverter]::ToUInt32($bytes, $ddOff + 4)
    $secTable   = $opt + $sizeOpt

    $sections = @()
    for ($i = 0; $i -lt $numSec; $i++) {
        $s = $secTable + ($i * 40)
        $sections += [pscustomobject]@{
            Name    = [System.Text.Encoding]::ASCII.GetString($bytes, $s, 8).Trim([char]0)
            VSize   = [BitConverter]::ToUInt32($bytes, $s + 8)
            VAddr   = [BitConverter]::ToUInt32($bytes, $s + 12)
            RawSize = [BitConverter]::ToUInt32($bytes, $s + 16)
            RawPtr  = [BitConverter]::ToUInt32($bytes, $s + 20)
        }
    }

    function RvaToOffset([uint32]$rva) {
        foreach ($sec in $sections) {
            $span = [Math]::Max($sec.VSize, $sec.RawSize)
            if ($rva -ge $sec.VAddr -and $rva -lt ($sec.VAddr + $span)) {
                return [int]($rva - $sec.VAddr + $sec.RawPtr)
            }
        }
        throw ("rva 0x{0:X} not in any section" -f $rva)
    }

    if ($exportRva -eq 0) { throw "no export directory" }
    $expOff = RvaToOffset $exportRva
    $numFuncs = [BitConverter]::ToUInt32($bytes, $expOff + 20)
    $numNames = [BitConverter]::ToUInt32($bytes, $expOff + 24)
    $addrFuncs = [BitConverter]::ToUInt32($bytes, $expOff + 28)
    $addrNames = [BitConverter]::ToUInt32($bytes, $expOff + 32)
    $addrOrds  = [BitConverter]::ToUInt32($bytes, $expOff + 36)

    $fOff = RvaToOffset $addrFuncs
    $nOff = RvaToOffset $addrNames
    $oOff = RvaToOffset $addrOrds

    for ($i = 0; $i -lt $numNames; $i++) {
        $nameRva = [BitConverter]::ToUInt32($bytes, $nOff + ($i * 4))
        $nameOff = RvaToOffset $nameRva
        $end = $nameOff
        while ($bytes[$end] -ne 0) { $end++ }
        $candidate = [System.Text.Encoding]::ASCII.GetString($bytes, $nameOff, $end - $nameOff)
        if ($candidate -ne $name) { continue }

        $ordinal = [BitConverter]::ToUInt16($bytes, $oOff + ($i * 2))
        $funcRva = [BitConverter]::ToUInt32($bytes, $fOff + ($ordinal * 4))

        if ($funcRva -ge $exportRva -and $funcRva -lt ($exportRva + $exportSize)) {
            $fwdOff = RvaToOffset $funcRva
            $fEnd = $fwdOff
            while ($bytes[$fEnd] -ne 0) { $fEnd++ }
            $forward = [System.Text.Encoding]::ASCII.GetString($bytes, $fwdOff, $fEnd - $fwdOff)
            $dot = $forward.IndexOf('.')
            return [pscustomobject]@{
                Kind = 'forward'
                Forward = $forward
                Module = $forward.Substring(0, $dot) + '.dll'
                Symbol = $forward.Substring($dot + 1)
            }
        }

        return [pscustomobject]@{
            Kind  = 'code'
            Rva   = $funcRva
            Bytes = $bytes[(RvaToOffset $funcRva)..((RvaToOffset $funcRva) + $Count - 1)]
        }
    }
    throw "export '$name' not found in $file"
}

$result = Read-Target -file $Path -name $Export

$depth = 0
while ($result.Kind -eq 'forward' -and $depth -lt 4) {
    $dir = Split-Path $Path -Parent
    $next = Join-Path $dir $result.Module
    Write-Host ("forward: {0} -> {1}" -f (Split-Path $Path -Leaf), $result.Forward)
    if (-not (Test-Path $next)) { throw "forwarder target missing: $next" }
    $Path = $next
    $result = Read-Target -file $Path -name $result.Symbol
    $depth++
}

if ($result.Kind -eq 'code') {
    Write-Host ("resolved: {0}!{1}  RVA 0x{2:X}" -f (Split-Path $Path -Leaf), $Export, $result.Rva)
    Write-Host ("bytes   : {0}" -f (($result.Bytes | ForEach-Object { '{0:X2}' -f $_ }) -join ' '))
    $first = $result.Bytes[0]
    switch ($first) {
        0xE9 { Write-Host "shape   : E9 rel32 jmp (already detoured?)" }
        0xFF { Write-Host "shape   : FF /2 or FF /4 group -- likely an import thunk" }
        0x48 { Write-Host "shape   : 48 -- REX.W prologue or movabs thunk" }
        default { Write-Host ("shape   : opcode 0x{0:X2}" -f $first) }
    }
}
