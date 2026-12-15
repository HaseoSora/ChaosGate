param(
    [string]$Out = (Join-Path (Split-Path $PSScriptRoot) 'plugins\Crt\runtime'),
    [string]$Cache = (Join-Path $env:LOCALAPPDATA 'ChaosGate-build\downloads'),
    [string]$Stub = '',
    [ValidateSet('Full', 'Std')][string]$MegaBezel = 'Full',
    # Words that must not appear in any staged file; publish.ps1 passes its Get-PrivateNeedles.
    [string[]]$Needles = @(@([Environment]::UserName) + ("$env:CHAOSGATE_PRIVATE_WORDS" -split ',' | ForEach-Object { $_.Trim() }) | Where-Object { $_.Length -ge 3 }),
    # The committed pin the archive must match; publish.ps1 passes plugins HEAD:Crt/runtime/crt-runtime.zip.sha256.
    [string]$ExpectedSha256 = '',
    # Accept whatever hash results, for a deliberate runtime change.
    [switch]$Repin
)
# Writes the CRT plugin's runtime into $Out: crt-runtime.zip (librashader, dxcompiler, the D3DX9 stub and the shaders),
# crt-runtime.zip.sha256 and crt-runtime.dlls.sha256 (rel=sha per DLL) for the plugin build, and the licence notices
# from the zip beside it.
# Downloads are pinned by SHA-256 and only unpacked, never run.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem

$librashader = @{
    Url  = 'https://github.com/SnowflakePowered/librashader/releases/download/librashader-v0.12.0/librashader-x86_64-windows-v0.12.0-optimized.zip'
    Zip  = '521fe0f364bfa705883f9e99fb1733a3a24f0f403bcc5591b6b78f6cff289183'
    Dll  = '1890f647c7fbe52d4cc591526db24367caca284996855c4565c6003c7e46f8cc'
}
$mbPin = @{
    Url = 'https://github.com/HyperspaceMadness/Mega_Bezel/releases/download/Mega_Bezel_V1.17.1_2024-04-14/Mega_Bezel_V1.17.1_2024-04-14.zip'
    Zip = '48ab0caef50b36134b2acc26fc70c401c5a61be19232aa34c6790934e2be09f8'
    Top = 'Mega_Bezel_V1.17.1_2024-04-14/Mega_Bezel/'
    # Changed copies in third_party\shaders\Mega_Bezel: SHA-256 of the upstream file each replaces, then of ours.
    Modified = @{
        'shaders/base/common/royale-geometry-functions.inc' = @('5a2ebb51ac988bd325df0d0300d9248186b8ded7ae40078bb48fdc3874eeaa17', 'b53451aedaa9a34956c673a167fd103bd3e2774d1158b2b9b029f5210b6f0ecb')
    }
}
# Changed files in third_party\shaders\slang-shaders: SHA-256 of the upstream file at the UPSTREAM.txt commit, of the
# unmodified in-repo copy (some files are kept with CRLF line endings, otherwise identical to upstream), then of ours.
$slangModified = @{
    'crt/shaders/crt-royale/src/geometry-functions.h' = @('0a4e93cc2f6bf524d7b83b777817fde65c83d7c5a7e390eda640e966bb5ad53d', '8a6551d97c4a352b080681f665fed4a8ff82d717b75320f3b44c22d888052bae', '56c01911671f40b84c6c1d0d108ad49ba9dd5adbac1b49b79831e05148619905')
}
$dxcPin = @{
    Url = 'https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.10.2611/dxc_2026_11_26.zip'
    Zip = 'c3a3a2ae487b80907671eb2b141749a875fe316f50de228d1bf20eb96374f113'
    Dll = '518cca724267f5d89e1ab5610b70cdcb29311ed65bb9f20ce956f451e7245238'
}
# Shipped beside the archive as well as inside it.
$notices = @(
    'librashader/LICENSE-MPL-2.0.md', 'librashader/README.txt',
    'librashader/DXC/LICENSE-LLVM.txt', 'librashader/DXC/LICENSE-MIT.txt', 'librashader/DXC/SOURCE.txt',
    'shaders/slang-shaders/UPSTREAM.txt', 'shaders/slang-shaders/crt/shaders/crt-royale/LICENSE.TXT',
    'shaders/slang-shaders/bezel/Mega_Bezel/CREDITS.txt', 'shaders/slang-shaders/bezel/Mega_Bezel/LICENSE-GPL-3.0.md',
    'shaders/slang-shaders/bezel/Mega_Bezel/SOURCE.txt', 'shaders/slang-shaders/bezel/Mega_Bezel/README.md'
)
$zipTime = [DateTimeOffset]::new(2000, 1, 1, 0, 0, 0, [TimeSpan]::Zero)
# Signed plugins are capped at a 32 MB zip; the archive is most of the Crt package.
$warnBytes = 30MB
$maxBytes = 31MB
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

function Copy-Entry($zip, [string]$name, [string]$to) {
    $e = $zip.Entries | Where-Object { $_.FullName.Replace('\', '/') -eq $name }
    if (@($e).Count -ne 1) { throw "$name not found once in the download." }
    New-Item -ItemType Directory -Force (Split-Path $to) | Out-Null
    [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $to, $true)
}

# ASCII and both UTF-16 alignments, as publish.ps1 checks its packages.
function Assert-NoNeedles([string]$dir) {
    if (-not $Needles) { throw 'No private words to check the runtime against.' }
    foreach ($f in Get-ChildItem $dir -Recurse -File) {
        $bytes = [IO.File]::ReadAllBytes($f.FullName)
        $texts = @([Text.Encoding]::ASCII.GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes))
        if ($bytes.Length -gt 1) { $texts += [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1) }
        foreach ($n in $Needles) {
            foreach ($t in $texts) {
                if ($t.IndexOf($n, [StringComparison]::OrdinalIgnoreCase) -ge 0) { throw "A private string is in $($f.FullName.Substring($dir.Length + 1)); nothing written." }
            }
        }
    }
}

function Test-Pinned([string]$path, [string]$sha) {
    if ((Get-FileHash $path -Algorithm SHA256).Hash -ne $sha.ToUpper()) { throw "$(Split-Path $path -Leaf) does not match its pinned SHA-256." }
}

# git status misses a -text file left CRLF by an older checkout (its stat data is unchanged); ls-files --eol shows it.
function Assert-CleanSources {
    $paths = @('third_party/shaders', 'third_party/librashader', 'third_party/dxc', 'overlay/compat/d3dx9_43.c')
    $dirty = @(git -C $root status --porcelain --untracked-files=all -- @paths)
    if ($LASTEXITCODE) { throw 'git status failed; the runtime is built only from a git checkout.' }
    if ($dirty.Count) { throw "Packed sources are modified or untracked ($($dirty.Count), first: $($dirty[0].Trim())); nothing written." }
    $eol = @(git -C $root ls-files --eol -- @paths)
    if ($LASTEXITCODE -or -not $eol.Count) { throw 'git ls-files failed; the runtime is built only from a git checkout.' }
    $stale = @($eol | Where-Object { $_ -match '^i/(\S*)\s+w/(\S*)\s+attr/-text\s' -and $Matches[1] -ne $Matches[2] })
    if ($stale.Count) { throw "Packed sources differ from the index in line endings ($($stale.Count), first: $(($stale[0] -split "`t")[-1])); re-check them out. Nothing written." }
}

if (-not $Repin -and $ExpectedSha256 -notmatch '^[0-9a-fA-F]{64}$') { throw 'Pass -ExpectedSha256 with the committed pin, or -Repin for a deliberate runtime change.' }
Assert-CleanSources

$work = Join-Path ([IO.Path]::GetTempPath()) "chaosgate-crt-runtime-$PID"
$staged = "$work-out"
if (Test-Path $work) { Remove-Item -Recurse -Force $work }
if (Test-Path $staged) { Remove-Item -Recurse -Force $staged }
New-Item -ItemType Directory -Force $work | Out-Null
try {
    # librashader
    $lib = Join-Path $work 'librashader'
    $zip = [IO.Compression.ZipFile]::OpenRead((Get-Pinned $librashader))
    try { Copy-Entry $zip 'librashader.dll' (Join-Path $lib 'librashader.dll') }
    finally { $zip.Dispose() }
    Test-Pinned (Join-Path $lib 'librashader.dll') $librashader.Dll
    Copy-Item (Join-Path $root 'third_party\librashader\LICENSE-MPL-2.0.md'), (Join-Path $root 'third_party\librashader\README.txt') $lib -Force

    # Only beside librashader.dll does the overlay load it.
    $zip = [IO.Compression.ZipFile]::OpenRead((Get-Pinned $dxcPin))
    try {
        Copy-Entry $zip 'bin/x64/dxcompiler.dll' (Join-Path $lib 'dxcompiler.dll')
        Copy-Entry $zip 'LICENSE-LLVM.txt' (Join-Path $lib 'DXC\LICENSE-LLVM.txt')
        Copy-Entry $zip 'LICENCE-MIT.txt' (Join-Path $lib 'DXC\LICENSE-MIT.txt')
    }
    finally { $zip.Dispose() }
    Test-Pinned (Join-Path $lib 'dxcompiler.dll') $dxcPin.Dll
    $sig = Get-AuthenticodeSignature (Join-Path $lib 'dxcompiler.dll')
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') { throw "dxcompiler.dll is not validly signed by Microsoft ($($sig.Status))." }
    Copy-Item (Join-Path $root 'third_party\dxc\SOURCE.txt') (Join-Path $lib 'DXC') -Force

    if (-not $Stub) {
        $tc = $env:LLVM_MINGW -replace '^/([a-zA-Z])/', '$1:/'
        $cc = if ($tc) { Join-Path $tc 'bin\x86_64-w64-mingw32-clang.exe' } else { '' }
        # The export directory carries the output file name.
        $Stub = Join-Path "$work-stub" 'd3dx9_43.dll'
        New-Item -ItemType Directory -Force "$work-stub" | Out-Null
        if ($cc -and (Test-Path $cc)) {
            & $cc -shared -s -O2 '-Wl,--no-insert-timestamp' -o $Stub (Join-Path $root 'overlay\compat\d3dx9_43.c')
            if ($LASTEXITCODE) { throw 'D3DX9 stub build failed.' }
        } else {
            $Stub = @('build-public', 'build') | ForEach-Object { Join-Path $root "overlay\$_\compat\d3dx9_43.dll" } | Where-Object { Test-Path $_ } | Select-Object -First 1
            # The overlay build's stub differs from the pinned one, so a pinned build needs llvm-mingw.
            if (-not $Repin) { throw 'Set LLVM_MINGW: the pinned runtime needs the D3DX9 stub built by llvm-mingw clang.' }
            if (-not $Stub) { throw 'No D3DX9 stub: set LLVM_MINGW or build the overlay first.' }
        }
    }
    New-Item -ItemType Directory -Force (Join-Path $lib 'compat') | Out-Null
    Copy-Item $Stub (Join-Path $lib 'compat\d3dx9_43.dll') -Force

    # shaders
    $slang = Join-Path $work 'shaders\slang-shaders'
    New-Item -ItemType Directory -Force $slang | Out-Null
    Copy-Item (Join-Path $root 'third_party\shaders\slang-shaders\*') $slang -Recurse
    foreach ($rel in $slangModified.Keys) { Test-Pinned (Join-Path $slang ($rel -replace '/', '\')) $slangModified[$rel][2] }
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
            $o = Join-Path $mb ($rel -replace '/', '\')
            New-Item -ItemType Directory -Force (Split-Path $o) | Out-Null
            [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $o, $true)
        }
    }
    finally { $zip.Dispose() }
    Get-ChildItem (Join-Path $root 'third_party\shaders\Mega_Bezel') -File | Copy-Item -Destination $mb -Force
    foreach ($rel in $mbPin.Modified.Keys) {
        if (-not $entries.ContainsKey($rel)) { throw "Mega Bezel $rel is not in the download." }
        $o = Join-Path $mb ($rel -replace '/', '\')
        if (-not (Test-Path $o)) { continue }
        Test-Pinned $o $mbPin.Modified[$rel][0]
        Copy-Item (Join-Path $root "third_party\shaders\Mega_Bezel\$($rel -replace '/', '\')") $o -Force
        Test-Pinned $o $mbPin.Modified[$rel][1]
    }

    Assert-NoNeedles $work

    # Same bytes for the same files: sorted entries, fixed timestamps.
    $sorted = [Collections.Generic.List[object]]::new()
    foreach ($f in Get-ChildItem $work -Recurse -File) { $sorted.Add([pscustomobject]@{ Rel = $f.FullName.Substring($work.Length + 1).Replace('\', '/'); Full = $f.FullName; Size = $f.Length }) }
    $sorted.Sort([Comparison[object]] { param($a, $b) [string]::CompareOrdinal($a.Rel, $b.Rel) })
    New-Item -ItemType Directory -Force $staged | Out-Null
    $archive = Join-Path $staged 'crt-runtime.zip'
    $z = [IO.Compression.ZipFile]::Open($archive, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($f in $sorted) {
            $e = $z.CreateEntry($f.Rel, [IO.Compression.CompressionLevel]::Optimal)
            $e.LastWriteTime = $zipTime
            $dst = $e.Open(); $src = [IO.File]::OpenRead($f.Full)
            try { $src.CopyTo($dst) } finally { $src.Dispose(); $dst.Dispose() }
        }
    }
    finally { $z.Dispose() }
    foreach ($n in $notices) {
        $from = Join-Path $work ($n -replace '/', '\')
        if (-not (Test-Path $from)) { throw "notice $n is missing." }
        $to = Join-Path $staged ($n -replace '/', '\')
        New-Item -ItemType Directory -Force (Split-Path $to) | Out-Null
        Copy-Item $from $to
    }
    $bytes = (Get-Item $archive).Length
    if ($bytes -gt $maxBytes) { throw "crt-runtime.zip is $bytes bytes, over the $maxBytes limit." }
    if ($bytes -gt $warnBytes) { Write-Warning "crt-runtime.zip is $bytes bytes, close to the 32 MB plugin limit." }
    $sha = (Get-FileHash $archive -Algorithm SHA256).Hash.ToLower()
    if (-not $Repin -and $sha -ne $ExpectedSha256.ToLower()) { throw "crt-runtime.zip has SHA-256 $sha, not the committed pin $($ExpectedSha256.ToLower()); nothing written. Use -Repin only for a deliberate runtime change." }
    [IO.File]::WriteAllText("$archive.sha256", $sha)
    $dlls = $sorted | Where-Object { $_.Rel -like '*.dll' } | ForEach-Object { "$($_.Rel)=$((Get-FileHash $_.Full -Algorithm SHA256).Hash.ToLower())" }
    [IO.File]::WriteAllText((Join-Path $staged 'crt-runtime.dlls.sha256'), ($dlls -join "`n"))
    # The old runtime stays as .old until the copy is complete and comes back if the copy fails.
    $Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out).TrimEnd('\')
    $old = "$Out.old"
    if ((Test-Path $old) -and -not (Test-Path $Out)) { Rename-Item $old (Split-Path $Out -Leaf) }
    if (Test-Path $old) { Remove-Item -Recurse -Force $old }
    New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
    if (Test-Path $Out) { Rename-Item $Out (Split-Path $old -Leaf) }
    try { Copy-Item $staged $Out -Recurse }
    catch {
        $copyError = $_
        Remove-Item -Recurse -Force $Out -ErrorAction SilentlyContinue
        if ((Test-Path $old) -and -not (Test-Path $Out)) { Rename-Item $old (Split-Path $Out -Leaf) -ErrorAction SilentlyContinue }
        throw $copyError
    }
    Remove-Item -Recurse -Force $old -ErrorAction SilentlyContinue
    if (Test-Path $old) { Write-Warning "Could not remove $old; delete it by hand." }
    $size = ($sorted | Measure-Object Size -Sum).Sum
    "crt-runtime.zip ($MegaBezel Mega Bezel): $($sorted.Count) files, $([Math]::Round($size / 1MB, 1)) MB unpacked, $([Math]::Round($bytes / 1MB, 1)) MB, SHA-256 $sha"
}
finally {
    Remove-Item -Recurse -Force $work, "$work-stub", $staged -ErrorAction SilentlyContinue
}
