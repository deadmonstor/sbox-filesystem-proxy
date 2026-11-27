# Installs or rolls back the proxy without overwriting the active DLL with a partial copy.
param(
	[Parameter(Mandatory)] [string]$GameDir,
	[string]$Proxy,
	[switch]$Uninstall
)
$ErrorActionPreference = "Stop"
$GameDir = (Resolve-Path -LiteralPath $GameDir).ProviderPath

$bin = Join-Path $GameDir "bin/win64"
$live = Join-Path $bin "filesystem_stdio.dll"
$original = Join-Path $bin "filesystem_stdio_original.dll"

function Test-Proxy([string]$path) {
	(Test-Path -LiteralPath $path -PathType Leaf) -and ((Get-Item -LiteralPath $path).VersionInfo.ProductName -eq "SboxFilesystemProxy")
}

function Publish-Dll([string]$source, [string]$destination) {
	$stage = Join-Path $bin ("fsproxy-" + [guid]::NewGuid() + ".tmp")
	try {
		Copy-Item -LiteralPath $source -Destination $stage
		if ([IO.File]::Exists($destination)) {
			[IO.File]::Replace($stage, $destination, [NullString]::Value)
		} else {
			[IO.File]::Move($stage, $destination)
		}
	} finally {
		if ([IO.File]::Exists($stage)) { Remove-Item -LiteralPath $stage }
	}
}

if ($Uninstall) {
	if ((Test-Path -LiteralPath $live -PathType Leaf) -and -not (Test-Proxy $live)) {
		Write-Host "The live DLL is not the proxy; nothing to restore."
		return
	}
	if (-not (Test-Path -LiteralPath $original -PathType Leaf) -or (Test-Proxy $original)) {
		throw "No usable backup at $original; restore the engine's DLL with Setup.bat or Steam."
	}
	Publish-Dll $original $live
	Write-Host "Restored $live"
	return
}

if (-not $Proxy) { $Proxy = Join-Path $PSScriptRoot "build/filesystem_stdio.dll" }
if (-not (Test-Proxy $Proxy)) { throw "No proxy build at $Proxy; run build.bat first." }
if (-not (Test-Path -LiteralPath $live -PathType Leaf)) { throw "$live not found; restore the engine's DLL first." }

if (Test-Proxy $live) {
	if (-not (Test-Path -LiteralPath $original -PathType Leaf) -or (Test-Proxy $original)) {
		throw "The proxy is installed but has no usable backup at $original; restore the engine's DLL first."
	}
} else {
	Publish-Dll $live $original
	Write-Host "Kept Valve's DLL as $original"
}

Publish-Dll $Proxy $live
Write-Host "Installed the filesystem proxy at $live"
