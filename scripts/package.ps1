# Build the release zip.
#
# Ships release artifacts only: no game data (*.csv), no sources, no build junk.
#   .\scripts\package.ps1
#   .\scripts\package.ps1 -Zip .\dist\AutoReverse-1.0.3-win-x64.zip
[CmdletBinding()]
param(
    [string]$Dll = 'dist\plugins\AutoReverse.dll',
    [string]$Zip
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$Root = Split-Path -Parent $PSScriptRoot
$Version = '1.1.1'   # keep in sync with kVersion in src\autoreverse.cpp and CHANGELOG top

if (-not $Zip) {
    $Zip = Join-Path $Root ("dist\AutoReverse-{0}-win-x64.zip" -f $Version)
}
if (-not [IO.Path]::IsPathRooted($Zip)) { $Zip = Join-Path (Get-Location) $Zip }
if (-not [IO.Path]::IsPathRooted($Dll)) { $Dll = Join-Path (Get-Location) $Dll }
$Zip = [IO.Path]::GetFullPath($Zip)
$Dll = [IO.Path]::GetFullPath($Dll)

if (-not (Test-Path -LiteralPath $Dll)) {
    throw "DLL not found: $Dll (run .\build.ps1 first)"
}

$Stage = Join-Path ([IO.Path]::GetTempPath()) ("autoreverse-pack-" + [guid]::NewGuid().ToString('N'))
$Pkg = Join-Path $Stage 'AutoReverse'
New-Item -ItemType Directory -Path (Join-Path $Pkg 'docs') -Force | Out-Null

function Copy-Into([string]$Relative) {
    $from = Join-Path $Root $Relative
    if (-not (Test-Path -LiteralPath $from)) { throw "Missing file: $Relative" }
    $to = Join-Path $Pkg $Relative
    $dir = Split-Path -Parent $to
    if (-not (Test-Path -LiteralPath $dir)) {
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
    }
    Copy-Item -LiteralPath $from -Destination $to -Force
}

Copy-Item -LiteralPath $Dll -Destination (Join-Path $Pkg 'AutoReverse.dll') -Force
Copy-Into 'README.md'
Copy-Into 'LICENSE'
Copy-Into 'THIRD-PARTY-NOTICES.md'
Copy-Into 'CHANGELOG.md'
Copy-Into 'docs\LIMITS.md'
Copy-Into 'docs\RULES.md'

# Nothing that must not ship
$bad = Get-ChildItem -Path $Pkg -Recurse -File |
    Where-Object { $_.Extension -in '.csv', '.o', '.obj', '.lib', '.pdb', '.cpp', '.h' }
if ($bad) {
    $names = ($bad | ForEach-Object { $_.FullName }) -join "`n"
    throw "Unexpected files in package:`n$names"
}

if (Test-Path -LiteralPath $Zip) { Remove-Item -LiteralPath $Zip -Force }
$zipDir = Split-Path -Parent $Zip
if (-not (Test-Path -LiteralPath $zipDir)) {
    New-Item -ItemType Directory -Path $zipDir -Force | Out-Null
}
Compress-Archive -Path $Pkg -DestinationPath $Zip -CompressionLevel Optimal

Get-Item -LiteralPath $Zip | Select-Object FullName, Length
Get-FileHash -LiteralPath $Zip -Algorithm SHA256 | Select-Object -ExpandProperty Hash

Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::OpenRead($Zip)
try {
    Write-Host '--- package content ---'
    $archive.Entries | ForEach-Object { "{0,10}  {1}" -f $_.Length, $_.FullName }
} finally {
    $archive.Dispose()
}
Remove-Item -LiteralPath $Stage -Recurse -Force
