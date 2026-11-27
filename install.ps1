# Puts the proxy in place of game/bin/win64/filesystem_stdio.dll, keeping Valve's DLL as filesystem_stdio_original.dll.
# Safe to rerun. Setup.bat restores the real filesystem_stdio.dll when its hash doesn't match the manifest; rerun this
# afterwards and the restored DLL becomes the new original.
param(
	[string]$GameDir = "C:/path/to/game",
	[string]$Proxy = (Join-Path $PSScriptRoot "build/filesystem_stdio.dll")
)
$ErrorActionPreference = "Stop"

$bin = Join-Path $GameDir "bin/win64"
$live = Join-Path $bin "filesystem_stdio.dll"
$original = Join-Path $bin "filesystem_stdio_original.dll"

function Test-Proxy([string]$path) {
	(Test-Path $path) -and ((Get-Item $path).VersionInfo.ProductName -eq "SboxFilesystemProxy")
}

if (-not (Test-Path $Proxy)) { throw "$Proxy not found; run build.bat first." }
if (-not (Test-Proxy $Proxy)) { throw "$Proxy isn't the proxy build." }
if (-not (Test-Path $live)) { throw "$live not found; run Setup.bat in the engine checkout first." }

if (Test-Proxy $live) {
	if (-not (Test-Path $original)) { throw "The proxy is installed but $original is gone; run Setup.bat, then this again." }
} else {
	Copy-Item $live $original -Force
	Write-Host "Kept Valve's DLL as $original"
}

try {
	Copy-Item $Proxy $live -Force
} catch {
	throw "Couldn't replace $live; close s&box and try again. ($_)"
}
Write-Host "Installed the filesystem proxy at $live"
