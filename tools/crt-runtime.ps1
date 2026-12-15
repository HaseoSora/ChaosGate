param(
    [Parameter(Mandatory)][string]$Dest,
    [string]$Cache = (Join-Path $env:LOCALAPPDATA 'ChaosGate-build\downloads'),
    [string]$Stub = '',
    [ValidateSet('Full', 'Std')][string]$MegaBezel = 'Full'
)
# Writes librashader\ and shaders\ for the CRT presets into $Dest (an app folder or a package staging folder).
# Downloads are pinned by SHA-256 and only unpacked, never run.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
Add-Type -AssemblyName System.IO.Compression.FileSystem

$librashader = @{
    Url  = 'https://github.com/SnowflakePowered/librashader/releases/download/librashader-v0.12.0/librashader-x86_64-windows-v0.12.0-optimized.zip'
    Zip  = '521fe0f364bfa705883f9e99fb1733a3a24f0f403bcc5591b6b78f6cff289183'
    Dll  = '1890f647c7fbe52d4cc591526db24367caca284996855c4565c6003c7e46f8cc'
}
$mbPin = @{
    Url = 'https://github.com/HyperspaceMadness/Mega_Bezel/releases/download/Mega_Bezel_V1.17.1_2024-04-14/Mega_Bezel_V1.17.1_2024-04-14.zip'
    Zip = '48ab0caef50b36134b2acc26fc70c401c5a61be19232aa34c6790934e2be09f8'
    Top = 'Mega_Bezel_V1.17.1_2024-04-14/Mega_Bezel/'
}
# Std: the STD and POTATO presets with everything they read.
$stdPresets = @('Presets/MBZ__3__STD.slangp', 'Presets/MBZ__5__POTATO.slangp')

function Get-Pinned([hashtable]$item) {
    New-Item -ItemType Directory -Force $Cache | Out-Null
    $path = Join-Path $Cache ([IO.Path]::GetFileName(([Uri]$item.Url).AbsolutePath))
    if (-not (Test-Path $path) -or (Get-FileHash $path -Algorithm SHA256).Hash -ne $item.Zip.ToUpper()) {
        Invoke-WebRequest $item.Url -OutFile $path -UseBasicParsing
    }
    $hash = (Get-FileHash $path -Algorithm SHA256).Hash
    if ($hash -ne $item.Zip.ToUpper()) { Remove-Item $path; throw "$path has SHA-256 $hash, not the pinned $($item.Zip)." }
    return $path
}

function Resolve-Rel([string]$from, [string]$rel) {
    $parts = [Collections.Generic.List[string]]::new()
    foreach ($p in (($from.Substring(0, $from.LastIndexOf('/') + 1) + $rel.Trim().Trim('"')) -split '/')) {
        if ($p -eq '..') { if ($parts.Count) { $parts.RemoveAt($parts.Count - 1) } } elseif ($p -and $p -ne '.') { $parts.Add($p) }
    }
    return $parts -join '/'
}

# Every Mega_Bezel file a preset reads (references, passes, includes, textures), relative to Mega_Bezel/.
function Get-Closure($entries, [string[]]$starts) {
    $text = @{}
    $need = [Collections.Generic.HashSet[string]]::new()
    $queue = [Collections.Generic.Queue[string]]::new()
    foreach ($s in $starts) { $queue.Enqueue($s) }
    while ($queue.Count) {
        $f = $queue.Dequeue()
        if (-not $need.Add($f)) { continue }
        $e = $entries[$f]
        if (-not $e -or $f -notmatch '\.(slangp|params|slang|inc|h)$') { continue }
        $r = [IO.StreamReader]::new($e.Open()); $body = $r.ReadToEnd(); $r.Dispose()
        $kv = @{}
        foreach ($line in $body -split "`n") {
            $l = $line.Trim()
            if ($l -match '^#(reference|include)\s+"([^"]+)"') { $queue.Enqueue((Resolve-Rel $f $Matches[2])); continue }
            if ($f -match '\.(slangp|params)$' -and $l -match '^([A-Za-z0-9_]+)\s*=\s*"?([^"#]*)"?') { $kv[$Matches[1]] = $Matches[2].Trim() }
        }
        foreach ($k in @($kv.Keys)) { if ($k -match '^shader\d+$') { $queue.Enqueue((Resolve-Rel $f $kv[$k])) } }
        if ($kv['textures']) { foreach ($t in $kv['textures'] -split ';') { if ($kv[$t.Trim()]) { $queue.Enqueue((Resolve-Rel $f $kv[$t.Trim()])) } } }
    }
    return $need
}

# librashader
$lib = Join-Path $Dest 'librashader'
New-Item -ItemType Directory -Force (Join-Path $lib 'compat') | Out-Null
$zip = [IO.Compression.ZipFile]::OpenRead((Get-Pinned $librashader))
try {
    $entry = $zip.Entries | Where-Object FullName -eq 'librashader.dll'
    [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $lib 'librashader.dll'), $true)
}
finally { $zip.Dispose() }
if ((Get-FileHash (Join-Path $lib 'librashader.dll') -Algorithm SHA256).Hash -ne $librashader.Dll.ToUpper()) { throw 'librashader.dll does not match its pinned SHA-256.' }
Copy-Item (Join-Path $root 'third_party\librashader\LICENSE-MPL-2.0.md'), (Join-Path $root 'third_party\librashader\README.txt') $lib -Force
if (-not $Stub) { $Stub = Join-Path $root 'overlay\build-public\compat\d3dx9_43.dll' }
if (-not (Test-Path $Stub)) { throw "No D3DX9 stub at $Stub; build the overlay first." }
Copy-Item $Stub (Join-Path $lib 'compat\d3dx9_43.dll') -Force

# shaders
$slang = Join-Path $Dest 'shaders\slang-shaders'
if (Test-Path $slang) { Remove-Item -Recurse -Force $slang }
New-Item -ItemType Directory -Force $slang | Out-Null
Copy-Item (Join-Path $root 'third_party\shaders\slang-shaders\*') $slang -Recurse
$mb = Join-Path $slang 'bezel\Mega_Bezel'
$zip = [IO.Compression.ZipFile]::OpenRead((Get-Pinned $mbPin))
try {
    $entries = @{}
    foreach ($e in $zip.Entries) {
        if ($e.FullName.StartsWith($mbPin.Top) -and $e.Name) { $entries[$e.FullName.Substring($mbPin.Top.Length)] = $e }
    }
    $keep = if ($MegaBezel -eq 'Std') { Get-Closure $entries ($stdPresets + 'README.md') } else { $entries.Keys }
    foreach ($rel in $keep) {
        $e = $entries[$rel]
        if (-not $e) { continue }
        $out = Join-Path $mb ($rel -replace '/', '\')
        New-Item -ItemType Directory -Force (Split-Path $out) | Out-Null
        [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $out, $true)
    }
}
finally { $zip.Dispose() }
Copy-Item (Join-Path $root 'third_party\shaders\Mega_Bezel\*') $mb -Force

$size = (Get-ChildItem $Dest -Recurse -File | Where-Object { $_.FullName -like "$lib*" -or $_.FullName -like "$slang*" } | Measure-Object Length -Sum).Sum
"librashader and shaders ($MegaBezel Mega Bezel) -> $Dest, $([Math]::Round($size / 1MB, 1)) MB"
