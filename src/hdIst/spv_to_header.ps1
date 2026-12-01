param(
    [Parameter(Mandatory = $true)] [string] $InputPath,
    [Parameter(Mandatory = $true)] [string] $OutputPath,
    [Parameter(Mandatory = $true)] [string] $Symbol
)

$bytes = [System.IO.File]::ReadAllBytes($InputPath)
if (($bytes.Length % 4) -ne 0) {
    throw "SPIR-V size must be a multiple of 4 bytes: $InputPath"
}

$words = [uint32[]]::new($bytes.Length / 4)
for ($i = 0; $i -lt $words.Length; ++$i) {
    $words[$i] = [BitConverter]::ToUInt32($bytes, $i * 4)
}

$lines = [System.Collections.Generic.List[string]]::new()
$lines.Add('#pragma once')
$lines.Add('#include <cstdint>')
$lines.Add('')
$lines.Add("static constexpr std::uint32_t $Symbol`[] = {")
for ($i = 0; $i -lt $words.Length; $i += 8) {
    $end = [Math]::Min($i + 8, $words.Length)
    $values = for ($j = $i; $j -lt $end; ++$j) {
        '    0x{0:x8}' -f $words[$j]
    }
    $suffix = if ($end -lt $words.Length) { ',' } else { '' }
    $lines.Add(($values -join ', ') + $suffix)
}
$lines.Add('};')
$lines.Add('')
[System.IO.File]::WriteAllLines($OutputPath, $lines, [System.Text.UTF8Encoding]::new($false))
