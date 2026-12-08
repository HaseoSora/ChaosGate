# Builds everything into -Out. Out\data (settings, saved login, logs, plugins) is kept.
# -PluginsOnly works while the game runs: installed plugins pick up the new version without a restart.
# -Package makes a clean public build in a temp folder and zips it next to -Out, with only the $Shared plugins.
# -Release -Plugins A,B builds those plugins public, signs them and updates pluginmaster.json in -ReleaseOut.
# -ReleaseApp -Notes "..." builds the package, signs it and writes ChaosGate-<version>.zip and chaosgate-release.json to -AppReleaseOut.
# CHAOSGATE_PRIVATE_WORDS (comma separated) adds words that must not appear in a package or release.
param(
    [string]$Out = (Join-Path $PSScriptRoot 'dist'),
    [string]$LlvmMingw = $env:LLVM_MINGW,
    [string]$LauncherConfig,
    [switch]$PluginsOnly,
    [switch]$Package,
    [switch]$Release,
    [string[]]$Plugins,
    [string]$ReleaseOut = (Join-Path $PSScriptRoot 'dist\plugin-release'),
    [string]$ReleaseUrl = 'https://github.com/marcovdss/ChaosGate/releases/download/plugins',
    [string]$Repo = 'marcovdss/ChaosGate',
    [switch]$ReleaseApp,
    [string]$Notes,
    [string]$MinVersion = '',
    [string]$AppReleaseOut = (Join-Path $PSScriptRoot 'dist\app-release')
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$Shared = @('BackgroundController', 'ChaosGateTweaks', 'PartyHud', 'Ping')
# Never built public: these ship art that is not ours to distribute. A LOCAL-ONLY file in a plugin folder does the same.
$LocalOnly = @('MenuSkin')
$LocalArtDir = Join-Path $root '..\menu-skin\out'

if ($LlvmMingw) { $env:LLVM_MINGW = $LlvmMingw -replace '\\', '/' }
$gitBash = Join-Path ${env:ProgramFiles} 'Git\bin\bash.exe'

function Build-Overlay {
    if (-not (Test-Path $gitBash)) { throw "Git Bash not found at $gitBash" }
    & $gitBash (Join-Path $root 'overlay/build.sh')
    if ($LASTEXITCODE) { throw 'overlay build failed' }
}

function Test-LocalOnly([string]$name) {
    return ($name -in $LocalOnly) -or (Test-Path (Join-Path $root "plugins\$name\LOCAL-ONLY"))
}

function Assert-NotLocalOnly([string[]]$names) {
    $bad = @($names | Where-Object { Test-LocalOnly $_ })
    if ($bad.Count) { throw "local-only plugin(s), never built public: $($bad -join ', ')" }
}

# Refuses a public folder holding a file byte-identical to local art.
function Assert-NoLocalArt([string]$dir) {
    if (-not (Test-Path $LocalArtDir)) { return }
    $local = @(Get-ChildItem $LocalArtDir -File -Filter *.png | ForEach-Object { (Get-FileHash $_.FullName -Algorithm SHA256).Hash })
    foreach ($file in Get-ChildItem $dir -Recurse -File) {
        if ((Get-FileHash $file.FullName -Algorithm SHA256).Hash -in $local) { throw "Local-only art found in $($file.FullName.Substring($dir.Length + 1)); not written." }
    }
}

function Publish-Plugins([string]$target, [string[]]$only) {
    Get-ChildItem (Join-Path $root 'plugins') -Filter *.csproj -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
        $name = $_.BaseName
        if ($only -and $name -notin $only) { return }
        if ($env:CHAOSGATE_PUBLIC -and (Test-LocalOnly $name)) { throw "plugin $name is local-only and is never built public" }
        $staging = Join-Path $env:TEMP "chaosgate-plugin-$name"
        if (Test-Path $staging) { Remove-Item $staging -Recurse -Force }
        dotnet publish $_.FullName -c Release -o $staging -nologo -v q
        if ($LASTEXITCODE) { throw "plugin $name publish failed" }
        $dest = Join-Path $target "plugins-available\$name"
        New-Item -ItemType Directory -Force $dest | Out-Null
        Copy-Item (Join-Path $staging '*') $dest -Recurse -Force
        Remove-Item $staging -Recurse -Force
        "plugin $name -> $dest"
    }
}

function Publish-Core([string]$target) {
    dotnet publish (Join-Path $root 'framework\ChaosGate.Framework\ChaosGate.Framework.csproj') -c Release -o (Join-Path $target 'framework') -nologo -v q
    if ($LASTEXITCODE) { throw 'framework publish failed' }
    dotnet publish (Join-Path $root 'launcher\ChaosGate.Launcher\ChaosGate.Launcher.csproj') -c Release -o $target -nologo -v q
    if ($LASTEXITCODE) { throw 'launcher publish failed' }
}

function Get-PrivateNeedles {
    if (-not $LauncherConfig -or -not (Test-Path $LauncherConfig)) { throw 'Pass -LauncherConfig <install>\Data\launcher.json so the package can be checked for the server address.' }
    $endpoint = (Get-Content $LauncherConfig -Raw | ConvertFrom-Json).public_endpoint
    if (-not $endpoint) { throw 'No public_endpoint in launcher.json; cannot check the package for the server address.' }
    $hostPart = $endpoint
    $colon = $endpoint.LastIndexOf(':')
    if ($colon -gt 0) { $hostPart = $endpoint.Substring(0, $colon) }
    $extra = @("$env:CHAOSGATE_PRIVATE_WORDS" -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_.Length -ge 3 })
    $needles = @([Environment]::UserName, $endpoint, $hostPart.Trim('[', ']')) + $extra | Where-Object { $_ } | Select-Object -Unique
    foreach ($needle in $needles) {
        if (($Repo -split '/')[0] -ieq $needle) { throw 'A private word equals the repository owner name; the scan would skip it.' }
    }
    return $needles
}

function Test-OfficialKey {
    $text = Get-Content (Join-Path $root 'framework\ChaosGate.Framework\OfficialKeys.cs') -Raw
    return $text -match '"[A-Za-z0-9+/]{43}="'
}

function Get-SignTool {
    $signDir = Join-Path $env:TEMP 'chaosgate-sign'
    dotnet build (Join-Path $root 'tools\ChaosGate.Sign\ChaosGate.Sign.csproj') -c Release -o $signDir -nologo -v q | Out-Host
    if ($LASTEXITCODE) { throw 'signing tool build failed' }
    return Join-Path $signDir 'chaosgate-sign.exe'
}

# The update addresses name the repository owner on purpose; only that address part is skipped by the scan.
$AllowedText = "github.com/$(($Repo -split '/')[0])/"

function Remove-Allowed([string]$text) {
    return [regex]::Replace($text, [regex]::Escape($AllowedText), '', 'IgnoreCase')
}

function Test-Contains([byte[]]$bytes, [string]$needle) {
    $texts = @([Text.Encoding]::ASCII.GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes))
    if ($bytes.Length -gt 1) { $texts += [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1) }
    foreach ($t in $texts) { if ((Remove-Allowed $t).IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0) { return $true } }
    return $false
}

# The serialized AssemblyMetadata("ChaosGateBuild", "public") blob; the bare name is also a string literal in every build.
function Test-PublicMark([byte[]]$bytes) {
    $mark = [string][char]14 + 'ChaosGateBuild' + [char]6 + 'public'
    return [Text.Encoding]::ASCII.GetString($bytes).Contains($mark)
}

# Public build of the whole package in a temp folder, checked for private strings and test builds.
function Build-PackageStaging([string[]]$needles) {
    $csproj = [xml](Get-Content (Join-Path $root 'launcher\ChaosGate.Launcher\ChaosGate.Launcher.csproj') -Raw)
    $version = ($csproj.Project.PropertyGroup | Where-Object { $_.Version } | Select-Object -First 1).Version
    Assert-NotLocalOnly $Shared
    $staging = Join-Path $env:TEMP 'chaosgate-package'
    if (Test-Path $staging) { Remove-Item $staging -Recurse -Force }
    $env:CHAOSGATE_PUBLIC = '1'
    try {
        Build-Overlay
        Publish-Core $staging
        Copy-Item (Join-Path $root 'overlay\build-public\chaosgate_overlay.dll') (Join-Path $staging 'overlay') -Force
        Publish-Plugins $staging $Shared
    }
    finally {
        Remove-Item Env:CHAOSGATE_PUBLIC -ErrorAction SilentlyContinue
    }
    Get-ChildItem $staging -Recurse -Include *.pdb, *.tmp, *.log, login.dat | Remove-Item -Force

    $framework = [IO.File]::ReadAllBytes((Join-Path $staging 'framework\ChaosGate.Framework.dll'))
    if (Test-Contains $framework 'Ext0') { throw 'The framework was built with the private extension; package not written.' }
    if (Test-Contains $framework 'CHAOSGATE_TEST_') { throw 'The framework is a test build; package not written.' }
    if (-not (Test-PublicMark $framework)) { throw 'The framework is not a public build; package not written.' }
    $launcher = [IO.File]::ReadAllBytes((Join-Path $staging 'ChaosGate.dll'))
    if (Test-Contains $launcher 'CHAOSGATE_TEST_') { throw 'The launcher is a test build; package not written.' }
    if (-not (Test-PublicMark $launcher)) { throw 'The launcher is not a public build; package not written.' }
    if (Test-Path (Join-Path $staging 'framework\ChaosGate.Framework.xml')) { throw 'The framework XML documentation is in the package; package not written.' }
    if (Test-Path (Join-Path $staging 'data')) { throw 'The package has a data folder; package not written.' }
    Assert-NoLocalArt $staging
    foreach ($file in Get-ChildItem $staging -Recurse -File) {
        $bytes = [IO.File]::ReadAllBytes($file.FullName)
        foreach ($needle in $needles) {
            if (Test-Contains $bytes $needle) { throw "Private string found in $($file.FullName.Substring($staging.Length + 1)); package not written." }
        }
    }
    return @{ Staging = $staging; Version = $version }
}

function New-Package {
    $pkg = Build-PackageStaging (Get-PrivateNeedles)
    $staging = $pkg.Staging
    $version = $pkg.Version
    $zip = Join-Path (Split-Path $Out) "ChaosGate-$version.zip"
    if (Test-Path $zip) { Remove-Item $zip -Force }
    Compress-Archive -Path (Join-Path $staging '*') -DestinationPath $zip
    Remove-Item $staging -Recurse -Force
    "package -> $zip"
    "$((Get-FileHash $zip).Hash.ToLower())  $(Split-Path $zip -Leaf)"
}

function New-AppRelease {
    if (-not (Test-OfficialKey)) { throw 'OfficialKeys.cs has no key, so no ChaosGate could check this release. Run keygen first.' }
    if (-not $Notes) { throw 'Pass -Notes with one or two short lines about the release.' }
    $needles = Get-PrivateNeedles
    foreach ($needle in $needles) {
        if ((Remove-Allowed $Notes).IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0) { throw 'The notes contain a private string; nothing written.' }
    }
    $signer = Get-SignTool
    $pkg = Build-PackageStaging $needles
    $tag = "v$($pkg.Version)"
    New-Item -ItemType Directory -Force $AppReleaseOut | Out-Null
    $notesFile = Join-Path $AppReleaseOut 'notes.txt'
    [IO.File]::WriteAllText($notesFile, $Notes.Trim() + "`n")
    try {
        $packArgs = @('app-pack', '--dir', $pkg.Staging, '--out', $AppReleaseOut, '--url', "https://github.com/$Repo/releases/download/$tag", '--notes-file', $notesFile)
        if ($MinVersion) { $packArgs += @('--min-version', $MinVersion) }
        & $signer @packArgs
        if ($LASTEXITCODE) { throw 'signing the release failed' }
    }
    finally {
        Remove-Item $pkg.Staging -Recurse -Force
    }
    $zip = Join-Path $AppReleaseOut "ChaosGate-$($pkg.Version).zip"
    $manifest = Join-Path $AppReleaseOut 'chaosgate-release.json'
    & $signer app-verify --manifest $manifest --zip $zip
    if ($LASTEXITCODE) { throw 'the release does not verify; nothing to upload' }

    ''
    'Upload (makes it the latest release, which ChaosGate checks):'
    "gh release create $tag `"$zip`" `"$manifest`" --repo $Repo --title `"ChaosGate $($pkg.Version)`" --notes-file `"$notesFile`" --latest"
}

function New-PluginRelease {
    if (-not $Plugins) { throw 'Pass -Plugins with the plugins to release, for example -Plugins AreaMap,PartyHud.' }
    Assert-NotLocalOnly $Plugins
    $needles = Get-PrivateNeedles
    $signer = Get-SignTool

    New-Item -ItemType Directory -Force $ReleaseOut | Out-Null
    $manifest = Join-Path $ReleaseOut 'pluginmaster.json'
    # Always start from the published list: a local one may hold entries whose zips never got uploaded.
    Remove-Item $manifest -ErrorAction SilentlyContinue
    try {
        Invoke-WebRequest "$ReleaseUrl/pluginmaster.json" -OutFile $manifest -UseBasicParsing
        'started from the published pluginmaster.json'
    }
    catch {
        Remove-Item $manifest -ErrorAction SilentlyContinue
        if ($_.Exception.Response.StatusCode.value__ -ne 404) { throw "could not read the published pluginmaster.json: $($_.Exception.Message)" }
        'no published pluginmaster.json yet; starting a new one'
    }

    $staging = Join-Path $env:TEMP 'chaosgate-plugin-release'
    if (Test-Path $staging) { Remove-Item $staging -Recurse -Force }
    $env:CHAOSGATE_PUBLIC = '1'
    try {
        Publish-Plugins $staging $Plugins
    }
    finally {
        Remove-Item Env:CHAOSGATE_PUBLIC -ErrorAction SilentlyContinue
    }
    $built = @(Get-ChildItem (Join-Path $staging 'plugins-available') -Directory -ErrorAction SilentlyContinue)
    $missing = @($Plugins | Where-Object { $_ -notin $built.Name })
    if ($missing.Count) { throw "not built (no plugins\<name>\<name>.csproj): $($missing -join ', ')" }
    Get-ChildItem $staging -Recurse -Include *.pdb, *.tmp, *.log | Remove-Item -Force
    Assert-NoLocalArt $staging

    $zips = @()
    foreach ($dir in $built) {
        $json = Get-Content (Join-Path $dir.FullName 'plugin.json') -Raw | ConvertFrom-Json
        if ($json.ApiLevel -eq 6) { throw "$($dir.Name) uses API level 6, which only private builds have; not released." }
        if (Get-ChildItem $dir.FullName -Recurse -Filter 'ChaosGate.Framework*') { throw "$($dir.Name) carries a copy of the framework; not released." }
        foreach ($file in Get-ChildItem $dir.FullName -Recurse -File) {
            $bytes = [IO.File]::ReadAllBytes($file.FullName)
            foreach ($needle in $needles) {
                if (Test-Contains $bytes $needle) { throw "Private string found in $($dir.Name)\$($file.Name); not released." }
            }
        }
        & $signer pack --dir $dir.FullName --out $ReleaseOut --url $ReleaseUrl --manifest $manifest
        if ($LASTEXITCODE) { throw "signing $($dir.Name) failed" }
        $zips += Join-Path $ReleaseOut "$($json.InternalName)-$($json.Version).zip"
    }
    Remove-Item $staging -Recurse -Force
    & $signer verify --manifest $manifest --zips $ReleaseOut
    if ($LASTEXITCODE) { throw 'the plugin list does not verify; nothing to upload' }

    ''
    'Upload (first time only: gh release create plugins --repo ' + $Repo + ' --prerelease --title Plugins --notes "Official ChaosGate plugins.")'
    "gh release upload plugins $(($zips | ForEach-Object { '"' + $_ + '"' }) -join ' ') --repo $Repo"
    "gh release upload plugins `"$manifest`" --repo $Repo --clobber"
}

if ($Package) {
    New-Package
    return
}

if ($Release) {
    New-PluginRelease
    return
}

if ($ReleaseApp) {
    New-AppRelease
    return
}

if ($PluginsOnly) {
    Publish-Plugins $Out
    return
}

if (Get-Process Re-Fragment, ChaosGate -ErrorAction SilentlyContinue) {
    throw 'Close the game and the ChaosGate launcher first; Windows locks the overlay DLL while they run.'
}

Build-Overlay
Publish-Core $Out
Publish-Plugins $Out

Get-FileHash (Join-Path $Out 'ChaosGate.exe'), (Join-Path $Out 'overlay\chaosgate_overlay.dll') |
    ForEach-Object { '{0}  {1}' -f $_.Hash.ToLower(), (Split-Path $_.Path -Leaf) }
