# Build AutoReverse (x64, GNU ABI, Zig/Clang).
#
# Inputs:
#   -ArkSdk    Path to an ArkFramework checkout (provides include\ark\plugin.h,
#              plugins\common\il2cpp_runtime.*, dist\libArkImGui.dll.a).
#   -Zig       Path to zig.exe. Defaults to PATH, then the winget shim.
#   -CompileOnly  Compile to object files only; skips link (used by CI, which has
#              no ArkImGui import library).
#
# Output: <OutDirectory>\plugins\AutoReverse.dll
[CmdletBinding()]
param(
    [string]$Zig,
    [string]$ArkSdk,
    [string]$ArkImGuiLib,
    [string]$OutDirectory = 'dist',
    [switch]$CompileOnly
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$Root          = $PSScriptRoot
$ObjDir        = Join-Path $Root '.build'
$PluginDir     = Join-Path $Root (Join-Path $OutDirectory 'plugins')
$ImGuiDir      = Join-Path $Root 'third_party\imgui-1.91.9b'
$RecommendedZig = '0.15.2'

# ---------------------------------------------------------------- ArkSdk
if (-not $ArkSdk) { $ArkSdk = $env:ARK_SDK }
if (-not $ArkSdk) {
    throw @'
Missing -ArkSdk (or ARK_SDK env var).

Clone the framework next to this repo and pass its root:
    git clone https://github.com/wuyu8512/ArkFramework.git sdk
    .\build.ps1 -ArkSdk .\sdk
'@
}
if (-not (Test-Path -LiteralPath $ArkSdk)) { throw "ArkSdk not found: $ArkSdk" }
$ArkSdk      = (Resolve-Path -LiteralPath $ArkSdk).Path
$CommonDir   = Join-Path $ArkSdk 'plugins\common'
$IncludeDir  = Join-Path $ArkSdk 'include'

foreach ($path in @($CommonDir, $IncludeDir, $ImGuiDir)) {
    if (-not (Test-Path -LiteralPath $path)) { throw "Missing dependency: $path" }
}
if (-not (Test-Path -LiteralPath (Join-Path $IncludeDir 'ark\plugin.h'))) {
    throw "Missing SDK header: $IncludeDir\ark\plugin.h"
}
if (-not (Test-Path -LiteralPath (Join-Path $ImGuiDir 'imgui.h'))) {
    throw "Missing vendored ImGui header: $ImGuiDir\imgui.h"
}

# ---------------------------------------------------------------- Zig
function Resolve-Zig([string]$explicit) {
    if ($explicit) {
        if (-not (Test-Path -LiteralPath $explicit)) { throw "Zig not found: $explicit" }
        return (Resolve-Path -LiteralPath $explicit).Path
    }
    $command = Get-Command zig -ErrorAction SilentlyContinue
    if ($command) { return $command.Source }
    $links = Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Links\zig.exe'
    if (Test-Path -LiteralPath $links) { return $links }
    return $null
}

$ZigExe = Resolve-Zig $Zig
if (-not $ZigExe) { throw 'zig.exe not found. Install with: winget install zig.zig' }
$zigVersion = (& $ZigExe version | Select-Object -First 1).Trim()
Write-Host "Zig: $ZigExe ($zigVersion)"
if ($zigVersion -ne $RecommendedZig) {
    Write-Warning "Zig $zigVersion differs from the recommended $RecommendedZig; build may break"
}

if (-not $env:ZIG_GLOBAL_CACHE_DIR) {
    $env:ZIG_GLOBAL_CACHE_DIR = Join-Path $ObjDir 'zig-global'
}
New-Item -ItemType Directory -Path $ObjDir, $PluginDir -Force | Out-Null

# ---------------------------------------------------------------- compile
$Target = @('-target', 'x86_64-windows-gnu', '-O2')
$CxxFlags = @('-std=c++20', '-DNOMINMAX', '-DUNICODE', '-D_UNICODE', '-DWIN32_LEAN_AND_MEAN',
              '-I' + $IncludeDir, '-I' + $CommonDir, '-I' + $ImGuiDir,
              '-DIMGUI_USER_CONFIG=<ark/imgui_config.h>',
              '-Wno-unused-parameter', '-Wno-missing-field-initializers')

$objects = @()
$index = 0
foreach ($source in @((Join-Path $Root 'src\autoreverse.cpp'),
                      (Join-Path $CommonDir 'il2cpp_runtime.cpp'),
                      (Join-Path $CommonDir 'unity_input.cpp'))) {
    $index++
    $object = Join-Path $ObjDir ("{0}_{1}.o" -f [IO.Path]::GetFileNameWithoutExtension($source), $index)
    Write-Host "Compile $source"
    & $ZigExe c++ -x c++ @CxxFlags @Target -c $source -o $object
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $source" }
    $objects += $object
}

if ($CompileOnly) {
    Write-Host 'CompileOnly: skipping link'
    Get-ChildItem $objects | Select-Object FullName, Length
    return
}

# ---------------------------------------------------------------- link
# $ArkImGuiLib may arrive as a param (explicit source file); otherwise seed from
# the SDK dist directory, keeping a copy inside .build for incremental builds.
$localLib = Join-Path $ObjDir 'libArkImGui.dll.a'
if (-not (Test-Path -LiteralPath $localLib)) {
    if ($ArkImGuiLib) {
        if (-not (Test-Path -LiteralPath $ArkImGuiLib)) { throw "Import library not found: $ArkImGuiLib" }
        Copy-Item -LiteralPath $ArkImGuiLib -Destination $localLib -Force
        Write-Host "Import library: copied from $ArkImGuiLib"
    } else {
        $fromSdk = Join-Path $ArkSdk 'dist\libArkImGui.dll.a'
        if (Test-Path -LiteralPath $fromSdk) {
            Copy-Item -LiteralPath $fromSdk -Destination $localLib -Force
            Write-Host "Import library: seeded from $fromSdk"
        } else {
            throw @"
Missing import library: libArkImGui.dll.a

Build the framework once so it emits dist\libArkImGui.dll.a, then rerun:
    cd $ArkSdk
    .\build.ps1

Or point at an existing file:  -ArkImGuiLib <path\to\libArkImGui.dll.a>
"@
        }
    }
}
$ArkImGuiLib = $localLib

$output = Join-Path $PluginDir 'AutoReverse.dll'
Write-Host "Link $output"
& $ZigExe c++ @Target -shared @objects $ArkImGuiLib '-luser32' '-o' $output
if ($LASTEXITCODE -ne 0) { throw 'link failed' }

Get-Item $output | Select-Object FullName, Length
Get-FileHash $output -Algorithm SHA256 | Select-Object -ExpandProperty Hash
