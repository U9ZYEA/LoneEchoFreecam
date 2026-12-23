# Rebuilds the call trace in nullovr.cpp.
#
# The first pass inserted a marker into whichever brace it found next, which mislabelled
# several entry points. This version walks line by line: a function heading arms a name,
# the very next line that opens a body consumes it, anything else clears it.

param(
    [string]$Source = 'nullhmd\nullovr.cpp'
)

$lines = Get-Content -LiteralPath $Source

$clean = New-Object System.Collections.Generic.List[string]
foreach ($line in $lines) {
    if ($line -match '^\s*traceCall\("ovr_[A-Za-z0-9_]+"\);$') { continue }
    if ($line -match '^\{    traceCall\("ovr_[A-Za-z0-9_]+"\);$') {
        $clean.Add('{')
        continue
    }
    $clean.Add($line)
}

$out = New-Object System.Collections.Generic.List[string]
$pending = $null
foreach ($line in $clean) {
    if ($line -match '^(?:OVR_PUBLIC_FUNCTION\([^)]*\)|ovrResult)\s+(ovr[A-Za-z0-9_]+)\s*\(') {
        $pending = $matches[1]
    }

    if ($pending -and $line -match '^\{') {
        $out.Add('{')
        $out.Add(('    traceCall("{0}");' -f $pending))
        $pending = $null
        continue
    }

    if ($pending -and $line -match '^;') {
        $pending = $null
    }

    $out.Add($line)
}

Set-Content -LiteralPath $Source -Value $out -Encoding UTF8
Write-Output ('traceCall markers: {0}' -f (Select-String -LiteralPath $Source -Pattern 'traceCall\(').Count)
