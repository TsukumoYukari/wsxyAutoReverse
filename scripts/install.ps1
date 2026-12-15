# Deploy AutoReverse.dll into an ArkFramework installation.
#
# Copies the built DLL into <Framework>\plugins\ and refreshes its write time.
# Refreshing the timestamp is required: Copy-Item preserves the source mtime and
# the framework's hot-reload watcher would otherwise see "no change".
#
#   .\install.ps1 -FrameworkDir 'C:\Games\ArkFramework'
#   .\install.ps1 -FrameworkDir 'C:\Games\ArkFramework' -Dll .\dist\plugins\AutoReverse.dll
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$FrameworkDir,

    [string]$Dll
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$Root = Split-Path -Parent $PSScriptRoot
if (-not $Dll) { $Dll = Join-Path $Root 'dist\plugins\AutoReverse.dll' }

if (-not (Test-Path -LiteralPath $Dll)) {
    throw "Plugin DLL not found: $Dll (run .\build.ps1 first)"
}
if (-not (Test-Path -LiteralPath $FrameworkDir)) {
    throw "Framework directory not found: $FrameworkDir"
}

$pluginDir = Join-Path $FrameworkDir 'plugins'
if (-not (Test-Path -LiteralPath $pluginDir)) {
    New-Item -ItemType Directory -Path $pluginDir -Force | Out-Null
    Write-Host "Created $pluginDir"
}

$target = Join-Path $pluginDir 'AutoReverse.dll'
Copy-Item -LiteralPath $Dll -Destination $target -Force
(Get-Item -LiteralPath $target).LastWriteTime = Get-Date

$info = Get-Item -LiteralPath $target
$hash = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
Write-Host ""
Write-Host "Installed: $($info.FullName)"
Write-Host "Size     : $($info.Length) bytes"
Write-Host "SHA256   : $hash"
Write-Host ""
Write-Host "Next: start the game, then enable 'reload on file change' in the"
Write-Host "framework UI. That checkbox is per session and resets to OFF on restart."
Write-Host "Verify with the framework log:"
Write-Host "    AR: initialize (abi=1 imgui=19191)"
Write-Host "    AR: builtin names 43 ids"
Write-Host "    AR: binding ok ... sell=yes"
Write-Host "    AR: hook installed"
