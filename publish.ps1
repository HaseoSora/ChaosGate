# Builds everything into -Out. Out\data (settings, saved login, logs, plugins) is kept.
# -PluginsOnly works while the game runs: installed plugins pick up the new version without a restart.
# -Package makes a clean public build in a temp folder and zips it next to -Out, with only the $Shared plugins (none by default).
# -Release -Plugins A,B builds those plugins public, signs them and updates pluginmaster.json in -ReleaseOut (-SeedList: start from this list when none is published yet). A version that is in the
# published testing list is promoted as tested (same zip). With -Testing it updates pluginmaster-testing.json in -TestingOut instead.
# With -Prebuilt <folder> it takes <folder>\<plugin> as built instead of building plugins\<plugin>.
# -ReleaseApp -Notes "..." builds the package, signs it and writes ChaosGate-<version>.zip and chaosgate-release.json to -AppReleaseOut.
# With -Beta it makes a test version for the rolling beta release in -BetaOut.
# -Revoke Name -UpTo 1.2.3|all -Reason "..." (or -Unrevoke Name) edits the published plugin list (-Testing: the testing list,
# where -UpTo must not be a version the main list released, nor all for a main-list plugin, unless -Force);
# -OverlayOff/-OverlayOn <client> edits the kill list in the latest release's chaosgate-release.json. Both print the upload line. One mode per run.
# CHAOSGATE_PRIVATE_WORDS (comma separated) adds words that must not appear in a package or release.
param(
    [string]$Out = (Join-Path $PSScriptRoot 'dist'),
    [string]$LlvmMingw = $env:LLVM_MINGW,
    [string]$LauncherConfig,
    [switch]$PluginsOnly,
    [switch]$Package,
    [switch]$Release,
    [string[]]$Plugins,
    [string]$Prebuilt,
    [string]$ReleaseOut = (Join-Path $PSScriptRoot 'dist\plugin-release'),
    [string]$ReleaseUrl = 'https://github.com/dotChaosGate/plugins/releases/download/plugins',
    [string]$Repo = 'dotChaosGate/ChaosGate',
    [string]$PluginRepo = 'dotChaosGate/plugins',
    [string]$SeedList,
    [switch]$ReleaseApp,
    [string]$Notes,
    [string]$MinVersion = '',
    [string]$AppReleaseOut = (Join-Path $PSScriptRoot 'dist\app-release'),
    [string]$Revoke,
    [string]$UpTo,
    [string]$Unrevoke,
    [string]$Reason = '',
    [string]$OverlayOff,
    [string]$OverlayOn,
    [string]$SafetyOut = (Join-Path $PSScriptRoot 'dist\safety-update'),
    [string]$ListEditOut = (Join-Path $PSScriptRoot 'dist\plugin-list-edit'),
    [switch]$Testing,
    [string]$TestingOut = (Join-Path $PSScriptRoot 'dist\plugin-testing'),
    [switch]$Beta,
    [switch]$Force,
    [string]$BetaOut = (Join-Path $PSScriptRoot 'dist\app-beta')
)
$ErrorActionPreference = 'Stop'
$modes = @($Package, $Release, $ReleaseApp, $PluginsOnly, [bool]($Revoke -or $Unrevoke), [bool]($OverlayOff -or $OverlayOn)) | Where-Object { $_ }
if (@($modes).Count -gt 1 -or ($Revoke -and $Unrevoke) -or ($OverlayOff -and $OverlayOn)) {
    throw 'Pass one of -Package, -Release, -ReleaseApp, -PluginsOnly, -Revoke, -Unrevoke, -OverlayOff or -OverlayOn per run.'
}
if ($Testing -and -not ($Release -or $Revoke -or $Unrevoke)) { throw '-Testing goes with -Release, -Revoke or -Unrevoke.' }
if ($Prebuilt -and -not $Release) { throw '-Prebuilt goes with -Release.' }
if ($Beta -and -not $ReleaseApp) { throw '-Beta goes with -ReleaseApp.' }
if ($Force -and -not ($Revoke -and $Testing)) { throw '-Force goes with -Revoke -Testing.' }
$StableList = 'pluginmaster.json'
$TestingList = 'pluginmaster-testing.json'
$BetaReleaseUrl = "https://github.com/$Repo/releases/download/beta/chaosgate-release.json"
$root = $PSScriptRoot
$AppReleaseUrl = "https://github.com/$Repo/releases/latest/download/chaosgate-release.json"
# Plugins bundled in the package; empty: every plugin installs from the plugin list.
$Shared = @()
# Never built public: these ship art that is not ours to distribute. A LOCAL-ONLY file in a plugin folder does the same.
$LocalOnly = @()
$LocalArtDir = Join-Path $root '..\menu-skin\out'

if ($LlvmMingw) { $env:LLVM_MINGW = $LlvmMingw -replace '\\', '/' }
$gitBash = Join-Path ${env:ProgramFiles} 'Git\bin\bash.exe'

function Build-Overlay {
    if (-not (Test-Path $gitBash)) { throw "Git Bash not found at $gitBash" }
    Remove-Item Env:CHAOSGATE_TEST -ErrorAction SilentlyContinue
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
        # The CRT runtime (librashader, dxcompiler, shaders) ships in the Crt plugin; public builds always repack it, and a
        # fresh clone has only the tracked pins.
        if ($name -eq 'Crt' -and ($env:CHAOSGATE_PUBLIC -or -not (Test-Path (Join-Path $_.DirectoryName 'runtime\crt-runtime.zip')))) {
            $scan = if ($env:CHAOSGATE_PUBLIC) { @{ Needles = Get-PrivateNeedles } } else { @{} }
            $pin = "$(git -C (Join-Path $root 'plugins') show HEAD:Crt/runtime/crt-runtime.zip.sha256 2>$null)".Trim()
            if ($LASTEXITCODE -or $pin -notmatch '^[0-9a-f]{64}$') { throw 'No committed CRT runtime pin at plugins HEAD:Crt/runtime/crt-runtime.zip.sha256.' }
            & (Join-Path $root 'tools\crt-runtime.ps1') -Out (Join-Path $_.DirectoryName 'runtime') -MegaBezel Full -ExpectedSha256 $pin @scan | Out-Host
        }
        dotnet publish $_.FullName -c Release -o $staging -nologo -v q
        if ($LASTEXITCODE) { throw "plugin $name publish failed" }
        $dest = Join-Path $target "plugins-available\$name"
        New-Item -ItemType Directory -Force $dest | Out-Null
        Copy-Item (Join-Path $staging '*') $dest -Recurse -Force
        Remove-Item $staging -Recurse -Force
        "plugin $name -> $dest"
    }
}

function Copy-Prebuilt([string]$target, [string[]]$names) {
    foreach ($name in $names) {
        $from = Join-Path $Prebuilt $name
        if (-not (Test-Path (Join-Path $from 'plugin.json'))) { continue }
        $json = Get-Content (Join-Path $from 'plugin.json') -Raw | ConvertFrom-Json
        if ($json.InternalName -cne $name) { throw "$from holds $($json.InternalName), not $name" }
        $dest = Join-Path $target 'plugins-available'
        New-Item -ItemType Directory -Force $dest | Out-Null
        Copy-Item $from $dest -Recurse
        "plugin $name -> $dest\$name (prebuilt)"
    }
}

# -NoDx12 leaves the DX12 loader out.
function Publish-Core([string]$target, [switch]$NoDx12) {
    dotnet publish (Join-Path $root 'framework\ChaosGate.Framework\ChaosGate.Framework.csproj') -c Release -o (Join-Path $target 'framework') -nologo -v q
    if ($LASTEXITCODE) { throw 'framework publish failed' }
    $extra = @()
    if ($NoDx12) { $extra += '-p:ChaosGateNoDx12=1' }
    dotnet publish (Join-Path $root 'launcher\ChaosGate.Launcher\ChaosGate.Launcher.csproj') -c Release -o $target -nologo -v q @extra
    if ($LASTEXITCODE) { throw 'launcher publish failed' }
    if ($NoDx12 -and (Test-Path (Join-Path $target 'dx12'))) { throw 'the DX12 loader is in a build that must not have it' }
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

function Assert-OverlayNotTest([string]$path, [string]$what) {
    if (Test-Contains ([IO.File]::ReadAllBytes($path)) 'CHAOSGATE_TEST_') { throw "The overlay is a test build; $what" }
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
    $props = [xml](Get-Content (Join-Path $root 'Directory.Build.props') -Raw)
    $version = ($props.Project.PropertyGroup | Where-Object { $_.ChaosGateVersion } | Select-Object -First 1).ChaosGateVersion
    if (-not $version) { throw 'No ChaosGateVersion in Directory.Build.props; package not written.' }
    Assert-NotLocalOnly $Shared
    $staging = Join-Path $env:TEMP 'chaosgate-package'
    if (Test-Path $staging) { Remove-Item $staging -Recurse -Force }
    $env:CHAOSGATE_PUBLIC = '1'
    try {
        Build-Overlay
        Publish-Core $staging
        Copy-Item (Join-Path $root 'overlay\build-public\chaosgate_overlay.dll') (Join-Path $staging 'overlay') -Force
        Copy-Item (Join-Path $root 'THIRD-PARTY-NOTICES.txt') $staging -Force
        if ($Shared.Count) { Publish-Plugins $staging $Shared }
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
    Assert-OverlayNotTest (Join-Path $staging 'overlay\chaosgate_overlay.dll') 'package not written.'
    if (-not (Test-PublicMark $launcher)) { throw 'The launcher is not a public build; package not written.' }
    # The SDK pads a three-part version with .0; a four-part test version stays as it is.
    $expect = if ($version.Split('.').Count -eq 3) { "$version.0" } else { $version }
    foreach ($dll in @('framework\ChaosGate.Framework.dll', 'ChaosGate.dll')) {
        $fv = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $staging $dll)).FileVersion
        if ($fv -ne $expect) { throw "$dll is version $fv, not $version; package not written." }
    }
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
    $outDir = if ($Beta) { $BetaOut } else { $AppReleaseOut }
    New-Item -ItemType Directory -Force $outDir | Out-Null
    $published = Get-Published $AppReleaseUrl (Join-Path $outDir 'published-release.json')
    $publishedBeta = $null
    if ($Beta) {
        $publishedBeta = Get-Published $BetaReleaseUrl (Join-Path $outDir 'published-beta.json')
        $betaVersion = Get-JsonVersion $publishedBeta
    }
    else {
        $safetySerial = Get-Serial $published 'Safety'
        Assert-NoPending 'Safety' $safetySerial @((Join-Path $SafetyOut 'chaosgate-release.json'))
    }
    $pkg = Build-PackageStaging $needles
    $tag = if ($Beta) { 'beta' } else { "v$($pkg.Version)" }
    $notesFile = Join-Path $outDir 'notes.txt'
    [IO.File]::WriteAllText($notesFile, $Notes.Trim() + "`n")
    try {
        $packArgs = @('app-pack', '--dir', $pkg.Staging, '--out', $outDir, '--url', "https://github.com/$Repo/releases/download/$tag", '--notes-file', $notesFile)
        if ($MinVersion) { $packArgs += @('--min-version', $MinVersion) }
        if ($Beta) {
            $packArgs += @('--channel', 'beta')
            if ($published) { $packArgs += @('--stable-from', $published) }
            if ($publishedBeta) { $packArgs += @('--beta-from', $publishedBeta) }
        }
        elseif ($published) { $packArgs += @('--safety-from', $published) }
        & $signer @packArgs
        if ($LASTEXITCODE) { throw 'signing the release failed' }
    }
    finally {
        Remove-Item $pkg.Staging -Recurse -Force
    }
    $zip = Join-Path $outDir "ChaosGate-$($pkg.Version).zip"
    $manifest = Join-Path $outDir 'chaosgate-release.json'
    & $signer app-verify --manifest $manifest --zip $zip
    if ($LASTEXITCODE) { throw 'the release does not verify; nothing to upload' }

    ''
    if ($Beta) {
        $now = Get-JsonVersion (Get-Published $BetaReleaseUrl (Join-Path $outDir 'published-check.json'))
        Remove-Item (Join-Path $outDir 'published-check.json') -ErrorAction SilentlyContinue
        if ($now -ne $betaVersion) { throw "The published test version changed from '$betaVersion' to '$now' during this run; nothing to upload. Run again." }
        'Upload (first time only: gh release create beta --repo ' + $Repo + ' --prerelease --title "ChaosGate test versions" --notes "Test versions of ChaosGate. Turn on ChaosGate test versions in the launcher settings to get them.")'
        "gh release upload beta `"$zip`" --repo $Repo"
        "gh release upload beta `"$manifest`" --repo $Repo --clobber"
        return
    }
    Assert-Unchanged $AppReleaseUrl (Join-Path $outDir 'published-check.json') 'Safety' $safetySerial
    'Upload (makes it the latest release, which ChaosGate checks):'
    "gh release create $tag `"$zip`" `"$manifest`" --repo $Repo --title `"ChaosGate $($pkg.Version)`" --notes-file `"$notesFile`" --latest"
}

# The Version field of a release file; empty when there is none.
function Get-JsonVersion([string]$path) {
    if (-not $path -or -not (Test-Path $path)) { return '' }
    return [string](Get-Content $path -Raw | ConvertFrom-Json).Version
}

function New-PluginRelease {
    if (-not $Plugins) { throw 'Pass -Plugins with the plugins to release, for example -Plugins AreaMap,PartyHud.' }
    Assert-NotLocalOnly $Plugins
    $needles = Get-PrivateNeedles
    $signer = Get-SignTool

    $outDir = if ($Testing) { $TestingOut } else { $ReleaseOut }
    $listName = if ($Testing) { $TestingList } else { $StableList }
    New-Item -ItemType Directory -Force $outDir | Out-Null
    $manifest = Join-Path $outDir $listName
    $published = Get-Published "$ReleaseUrl/$listName" (Join-Path $outDir "published-$listName")
    $listSerial = Get-Serial $published 'List'
    Assert-NoPending 'List' $listSerial @($manifest, (Join-Path $ListEditOut $listName))
    # The other list: testing versions must be above the stable ones; stable releases promote a version already in testing.
    $otherName = if ($Testing) { $StableList } else { $TestingList }
    $other = Get-Published "$ReleaseUrl/$otherName" (Join-Path $outDir "published-$otherName")
    # Always start from the published list: a local one may hold entries whose zips never got uploaded.
    Remove-Item $manifest -ErrorAction SilentlyContinue
    if ($published) {
        Copy-Item $published $manifest
        "started from the published $listName"
    }
    elseif ($SeedList) {
        # Nothing published at this address yet: continue the serial and history of a list published elsewhere.
        Copy-Item $SeedList $manifest
        "no published $listName yet; starting from $SeedList"
    }
    else {
        "no published $listName yet; starting a new one"
    }

    $staging = Join-Path $env:TEMP 'chaosgate-plugin-release'
    if (Test-Path $staging) { Remove-Item $staging -Recurse -Force }
    if ($Prebuilt) { Copy-Prebuilt $staging $Plugins }
    else {
        $env:CHAOSGATE_PUBLIC = '1'
        try {
            Publish-Plugins $staging $Plugins
        }
        finally {
            Remove-Item Env:CHAOSGATE_PUBLIC -ErrorAction SilentlyContinue
        }
    }
    $built = @(Get-ChildItem (Join-Path $staging 'plugins-available') -Directory -ErrorAction SilentlyContinue)
    $missing = @($Plugins | Where-Object { $_ -notin $built.Name })
    if ($missing.Count) { throw "not built (no $(if ($Prebuilt) { "$Prebuilt\<name>" } else { 'plugins\<name>\<name>.csproj' })): $($missing -join ', ')" }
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
        if (-not $Testing -and (Test-Listed $other $json.InternalName $json.Version)) {
            & $signer promote --manifest $manifest --from $other --name $json.InternalName --version $json.Version
            if ($LASTEXITCODE) { throw "promoting $($dir.Name) failed" }
            continue
        }
        $packArgs = @('pack', '--dir', $dir.FullName, '--out', $outDir, '--url', $ReleaseUrl, '--manifest', $manifest)
        if ($Testing) {
            $packArgs += @('--track', 'testing')
            if ($other) { $packArgs += @('--stable', $other) }
        }
        elseif ($other) { $packArgs += @('--testing', $other) }
        & $signer @packArgs
        if ($LASTEXITCODE) { throw "signing $($dir.Name) failed" }
        $zips += Join-Path $outDir "$($json.InternalName)-$($json.Version).zip"
    }
    Remove-Item $staging -Recurse -Force
    $trackArgs = if ($Testing) { @('--track', 'testing') } else { @() }
    & $signer seal --manifest $manifest @trackArgs
    if ($LASTEXITCODE) { throw 'signing the plugin list failed' }
    & $signer verify --manifest $manifest --zips $outDir
    if ($LASTEXITCODE) { throw 'the plugin list does not verify; nothing to upload' }
    Assert-Unchanged "$ReleaseUrl/$listName" (Join-Path $outDir 'published-check.json') 'List' $listSerial

    ''
    'Upload (first time only: gh release create plugins --repo ' + $PluginRepo + ' --title Plugins --notes "Official ChaosGate plugins.")'
    if ($zips.Count) { "gh release upload plugins $(($zips | ForEach-Object { '"' + $_ + '"' }) -join ' ') --repo $PluginRepo" }
    "gh release upload plugins `"$manifest`" --repo $PluginRepo --clobber"
}

# True when a published list file has this plugin at this version.
function Test-Listed([string]$path, [string]$name, [string]$version) {
    if (-not $path -or -not (Test-Path $path)) { return $false }
    $list = Get-Content $path -Raw | ConvertFrom-Json
    return [bool](@($list.Plugins) | Where-Object { $_.InternalName -ieq $name -and $_.Version -eq $version })
}

# Downloads a published file; returns its path, or $null on 404.
function Get-Published([string]$url, [string]$path) {
    Remove-Item $path -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
    try {
        Invoke-WebRequest $url -OutFile $path -UseBasicParsing
        return $path
    }
    catch {
        Remove-Item $path -ErrorAction SilentlyContinue
        if ($_.Exception.Response.StatusCode.value__ -ne 404) { throw "could not read $($url): $($_.Exception.Message)" }
        return $null
    }
}

# The signed serial of a list block ('List' in pluginmaster.json, 'Safety' in chaosgate-release.json); 0 when absent.
function Get-Serial([string]$path, [string]$block) {
    if (-not $path -or -not (Test-Path $path)) { return [long]0 }
    $json = Get-Content $path -Raw | ConvertFrom-Json
    if (-not $json.$block) { return [long]0 }
    return [long]$json.$block.Serial
}

# A local file sealed above the published serial was signed but maybe never uploaded; a second edit would sign the same serial twice.
function Assert-NoPending([string]$block, [long]$published, [string[]]$paths) {
    foreach ($path in $paths) {
        $serial = Get-Serial $path $block
        if ($serial -gt $published) { throw "$path has $block serial $serial, above the published $published. Upload it or delete it first." }
    }
}

# Refuses to print an upload line when someone published a newer list while this one was built.
function Assert-Unchanged([string]$url, [string]$path, [string]$block, [long]$expected) {
    $now = Get-Serial (Get-Published $url $path) $block
    Remove-Item $path -ErrorAction SilentlyContinue
    if ($now -ne $expected) { throw "The published $block serial changed from $expected to $now during this run; nothing to upload. Run again." }
}

function Assert-PublicText([string]$text) {
    foreach ($needle in Get-PrivateNeedles) {
        if ((Remove-Allowed $text).IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0) { throw 'The reason contains a private string; nothing written.' }
    }
}

function Edit-PluginList {
    $signer = Get-SignTool
    $listName = if ($Testing) { $TestingList } else { $StableList }
    $releaseOutDir = if ($Testing) { $TestingOut } else { $ReleaseOut }
    $trackArgs = if ($Testing) { @('--track', 'testing') } else { @() }
    $manifest = Join-Path $ListEditOut $listName
    $published = Get-Published "$ReleaseUrl/$listName" (Join-Path $ListEditOut "published-$listName")
    if (-not $published) { throw "no published $listName" }
    $listSerial = Get-Serial $published 'List'
    Assert-NoPending 'List' $listSerial @($manifest, (Join-Path $releaseOutDir $listName))
    Copy-Item $published $manifest -Force
    if ($Revoke) {
        if (-not $UpTo -or -not $Reason) { throw 'Pass -UpTo <version|all> and -Reason "..." with -Revoke.' }
        Assert-PublicText $Reason
        if ($Testing) {
            # A testing revocation must not target a version the main list released unless -Force.
            $stablePath = Join-Path $ListEditOut "published-$StableList"
            [void](Get-Published "$ReleaseUrl/$StableList" $stablePath)
            $trackArgs += @('--stable', $stablePath)
            if ($Force) { $trackArgs += @('--force', 'yes') }
        }
        & $signer revoke --manifest $manifest --name $Revoke --upto $UpTo --reason $Reason @trackArgs
    }
    else {
        & $signer unrevoke --manifest $manifest --name $Unrevoke @trackArgs
    }
    if ($LASTEXITCODE) { throw 'editing the plugin list failed' }
    & $signer verify --manifest $manifest
    if ($LASTEXITCODE) { throw 'the plugin list does not verify; nothing to upload' }
    Assert-Unchanged "$ReleaseUrl/$listName" (Join-Path $ListEditOut 'published-check.json') 'List' $listSerial
    ''
    "gh release upload plugins `"$manifest`" --repo $PluginRepo --clobber"
}

function Edit-OverlaySafety {
    $signer = Get-SignTool
    $manifest = Join-Path $SafetyOut 'chaosgate-release.json'
    $published = Get-Published $AppReleaseUrl (Join-Path $SafetyOut 'published-release.json')
    if (-not $published) { throw 'no published chaosgate-release.json' }
    $safetySerial = Get-Serial $published 'Safety'
    Assert-NoPending 'Safety' $safetySerial @($manifest)
    Copy-Item $published $manifest -Force
    if ($OverlayOff) {
        if (-not $Reason) { throw 'Pass -Reason "..." with -OverlayOff.' }
        Assert-PublicText $Reason
        & $signer overlay-off --manifest $manifest --client $OverlayOff --reason $Reason
    }
    else {
        & $signer overlay-on --manifest $manifest --client $OverlayOn
    }
    if ($LASTEXITCODE) { throw 'editing the kill list failed' }
    & $signer app-verify --manifest $manifest
    if ($LASTEXITCODE) { throw 'the release file does not verify; nothing to upload' }
    Assert-Unchanged $AppReleaseUrl (Join-Path $SafetyOut 'published-check.json') 'Safety' $safetySerial
    $version = (Get-Content $manifest -Raw | ConvertFrom-Json).Version
    ''
    'Upload (replaces the file on the latest release; the release itself stays):'
    "gh release upload v$version `"$manifest`" --repo $Repo --clobber"
}

if ($Revoke -or $Unrevoke) {
    Edit-PluginList
    return
}

if ($OverlayOff -or $OverlayOn) {
    Edit-OverlaySafety
    return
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

if (Get-Process Epitaph, Re-Fragment, ChaosGate, 'ChaosGate Launcher' -ErrorAction SilentlyContinue) {
    throw 'Close the game and the ChaosGate launcher first; Windows locks the overlay DLL while they run.'
}

Build-Overlay
Publish-Core $Out
Assert-OverlayNotTest (Join-Path $Out 'overlay\chaosgate_overlay.dll') 'not published.'
Publish-Plugins $Out

Get-FileHash (Join-Path $Out 'ChaosGate.exe'), (Join-Path $Out 'overlay\chaosgate_overlay.dll') |
    ForEach-Object { '{0}  {1}' -f $_.Hash.ToLower(), (Split-Path $_.Path -Leaf) }
