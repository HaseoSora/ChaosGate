# Builds everything into -Out. Out\data (settings, saved login, logs, plugins) is kept.
# -PluginsOnly works while the game runs: installed plugins pick up the new version without a restart.
# -Package makes a clean public build in a temp folder and zips it next to -Out, with only the $Shared plugins.
param(
    [string]$Out = (Join-Path $PSScriptRoot 'dist'),
    [string]$LlvmMingw = $env:LLVM_MINGW,
    [string]$LauncherConfig,
    [switch]$PluginsOnly,
    [switch]$Package
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$Shared = @('BackgroundController', 'ChaosGateTweaks', 'PartyHud', 'Ping')

if ($LlvmMingw) { $env:LLVM_MINGW = $LlvmMingw -replace '\\', '/' }
$gitBash = Join-Path ${env:ProgramFiles} 'Git\bin\bash.exe'

function Build-Overlay {
    if (-not (Test-Path $gitBash)) { throw "Git Bash not found at $gitBash" }
    & $gitBash (Join-Path $root 'overlay/build.sh')
    if ($LASTEXITCODE) { throw 'overlay build failed' }
}

function Publish-Plugins([string]$target, [string[]]$only) {
    Get-ChildItem (Join-Path $root 'plugins') -Filter *.csproj -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
        $name = $_.BaseName
        if ($only -and $name -notin $only) { return }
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
    return @([Environment]::UserName, $endpoint, $hostPart.Trim('[', ']')) | Where-Object { $_ } | Select-Object -Unique
}

function Test-Contains([byte[]]$bytes, [string]$needle) {
    $texts = @([Text.Encoding]::ASCII.GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes))
    if ($bytes.Length -gt 1) { $texts += [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1) }
    foreach ($t in $texts) { if ($t.IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0) { return $true } }
    return $false
}

function New-Package {
    $needles = Get-PrivateNeedles
    $csproj = [xml](Get-Content (Join-Path $root 'launcher\ChaosGate.Launcher\ChaosGate.Launcher.csproj') -Raw)
    $version = ($csproj.Project.PropertyGroup | Where-Object { $_.Version } | Select-Object -First 1).Version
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
    if (Test-Path (Join-Path $staging 'framework\ChaosGate.Framework.xml')) { throw 'The framework XML documentation is in the package; package not written.' }
    foreach ($file in Get-ChildItem $staging -Recurse -File) {
        $bytes = [IO.File]::ReadAllBytes($file.FullName)
        foreach ($needle in $needles) {
            if (Test-Contains $bytes $needle) { throw "Private string found in $($file.FullName.Substring($staging.Length + 1)); package not written." }
        }
    }

    $zip = Join-Path (Split-Path $Out) "ChaosGate-$version.zip"
    if (Test-Path $zip) { Remove-Item $zip -Force }
    Compress-Archive -Path (Join-Path $staging '*') -DestinationPath $zip
    Remove-Item $staging -Recurse -Force
    "package -> $zip"
    "$((Get-FileHash $zip).Hash.ToLower())  $(Split-Path $zip -Leaf)"
}

if ($Package) {
    New-Package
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
