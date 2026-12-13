param(
    [Parameter(Mandatory = $true)][string]$LlvmMingw,
    [string]$Layer = (Join-Path $PSScriptRoot '..\overlay\build-test'),
    [ValidateSet('Vulkan','DX12')][string]$Renderer = 'Vulkan'
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$compiler = Join-Path $LlvmMingw 'bin\clang++.exe'
$layerDir = (Resolve-Path $Layer).Path
$scratch = Join-Path ([System.IO.Path]::GetTempPath()) ("chaosgate-stream-test-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $scratch | Out-Null
$exe = Join-Path $scratch 'streamed-texture-pack-test.exe'
if ($Renderer -eq 'DX12') {
    $source = Join-Path $PSScriptRoot 'dx12_streamed_texture_pack_test.cpp'
    & $compiler -std=c++20 -O2 -static -municode $source -ld3d12 -o $exe
} else {
    $source = Join-Path $PSScriptRoot 'streamed_texture_pack_test.cpp'
    & $compiler -std=c++20 -O2 -static "-I$root/third_party/Vulkan-Headers/include" $source -o $exe
}
if ($LASTEXITCODE -ne 0) { throw 'Test harness build failed.' }

$originalHome, $originalLayer, $originalInstances = $env:CHAOSGATE_HOME, $env:VK_ADD_LAYER_PATH, $env:VK_INSTANCE_LAYERS
try {
    $env:CHAOSGATE_HOME = $scratch
    $env:VK_ADD_LAYER_PATH = $layerDir
    $env:VK_INSTANCE_LAYERS = 'VK_LAYER_CHAOSGATE_overlay'
    if ($Renderer -eq 'DX12') {
        & $exe (Join-Path $layerDir 'chaosgate_overlay.dll')
    } else {
        & $exe
    }
    if ($LASTEXITCODE -ne 0) { throw "$Renderer test failed (exit code $LASTEXITCODE)." }
    $log = Get-ChildItem -LiteralPath (Join-Path $scratch 'logs') -Filter 'overlay-*.log' |
        Select-Object -First 1
    if (!$log) { throw 'The test overlay wrote no log.' }
    $messages = Get-Content -LiteralPath $log.FullName -Raw
    if ($messages -notmatch "promoted 256x256.*to 1024x1024 with 'on-demand texture pack'") {
        throw "No streamed HD upload was recorded. See $($log.FullName)."
    }
    if ($messages -notmatch "shows the game's pixels at (HD|4x)") {
        throw "The original pixels were not restored. See $($log.FullName)."
    }
    Write-Output "Streamed upload and restoration verified. Log: $($log.FullName)"
} finally {
    $env:CHAOSGATE_HOME, $env:VK_ADD_LAYER_PATH, $env:VK_INSTANCE_LAYERS = $originalHome, $originalLayer, $originalInstances
}
