# Before/after for sbox-dev.exe opening a project. Each round opens the editor twice:
#   before  the proxy with SBOX_FSPROXY=count: Valve's lookups unchanged, every one counted and timed
#   after   the proxy with the caches on
# "Ready" is the "Bootstrap Init Done" line in logs/sbox-dev.log, which the engine logs once the project has loaded
# (after IToolsDll.LoadProject), measured from process start. data/startup-profile.json would be better, but this
# engine build never writes it. Stage times come from the editor's own log lines. The proxy's counters come from its
# 2-second stats file (SBOX_FSPROXY_SNAPSHOT=1), since the editor is killed if it doesn't close by itself.
# -Cold: before every launch, take away the project's compiled files (every untracked *_c under the project) and its
# content build records (.sbox/build), so the editor compiles everything. The originals are moved to a sibling
# "<project>-coldbench-backup" folder first and put back afterwards; what the runs compiled is deleted between runs.
# Results go to results/filesystem-proxy/<run-id>/. Close s&box first.
param(
	[Parameter(Mandatory)] [string]$Project,
	[int]$Runs = 2,
	[string]$GameDir = "C:/path/to/game",
	[int]$TimeoutSec = 900,
	[switch]$Cold,
	[ValidateSet("both", "before", "after")] [string]$Which = "both", # which side(s) each round runs
	[switch]$Diag                                                     # SBOX_FSPROXY_DIAG=1: where lookups go
)
$ErrorActionPreference = "Stop"

$runId = (Get-Date -Format "yyyyMMdd-HHmmss") + "-editor-" + [IO.Path]::GetFileNameWithoutExtension($Project)
$out = Join-Path $PSScriptRoot "../../results/filesystem-proxy/$runId"
New-Item -ItemType Directory -Force $out | Out-Null
$out = (Resolve-Path $out).Path
$editorLog = Join-Path $GameDir "logs/sbox-dev.log"

& (Join-Path $PSScriptRoot "install.ps1") -GameDir $GameDir | Out-Null

$projectDir = Split-Path -Parent (Resolve-Path $Project).Path
$backup = "$projectDir-coldbench-backup"

# Untracked compiled files (*.*_c) under the project, relative paths. Tracked ones (shader_c in git) stay.
function Get-CompiledFiles {
	$tracked = @{}
	$paths = & git -C $projectDir -c core.quotepath=false ls-files -- '*_c'
	if ($LASTEXITCODE -ne 0) { throw "Can't identify tracked compiled files in $projectDir; refusing to run cold." }
	foreach ($f in $paths) { $tracked[$f.Replace('/', '\')] = $true }
	Get-ChildItem $projectDir -Recurse -File -Filter '*.*_c' |
		Where-Object { $_.FullName -notmatch '\\(\.git|\.sbox|obj|bin)\\' } |
		ForEach-Object { $_.FullName.Substring($projectDir.Length + 1) } |
		Where-Object { -not $tracked.ContainsKey($_) }
}

# First call moves the originals into $backup; later calls delete what the previous run compiled.
function Clear-Compiled([bool]$first) {
	$files = @(Get-CompiledFiles)
	foreach ($rel in $files) {
		$src = Join-Path $projectDir $rel
		if ($first) {
			$dst = Join-Path $backup $rel
			New-Item -ItemType Directory -Force (Split-Path -Parent $dst) | Out-Null
			Move-Item -LiteralPath $src -Destination $dst
		} else {
			Remove-Item -LiteralPath $src
		}
	}
	$build = Join-Path $projectDir ".sbox/build"
	if (Test-Path $build) {
		if ($first) { New-Item -ItemType Directory -Force (Join-Path $backup ".sbox") | Out-Null; Move-Item $build (Join-Path $backup ".sbox/build") }
		else { Remove-Item -Recurse -Force $build }
	}
	Write-Host ("{0} {1} compiled files and .sbox/build" -f $(if ($first) { "Moved aside" } else { "Deleted" }), $files.Count)
}

# Puts the originals back over whatever the runs compiled.
function Restore-Compiled {
	if (-not (Test-Path $backup)) { return }
	$build = Join-Path $projectDir ".sbox/build"
	if (Test-Path (Join-Path $backup ".sbox/build")) {
		if (Test-Path $build) { Remove-Item -Recurse -Force $build }
		Move-Item (Join-Path $backup ".sbox/build") $build
	}
	& robocopy $backup $projectDir /E /MOVE /IS /IT /NFL /NDL /NJH /NJS /NP | Out-Null
	if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($LASTEXITCODE); the originals are still in $backup" }
	if (Test-Path $backup) { Remove-Item -Recurse -Force $backup }
	Write-Host "Restored the original compiled files"
}

# This launch's log lines as (time, text). The editor sometimes appends a new launch to the same sbox-dev.log instead
# of starting a new file, so keep only the lines from after this process started.
function Get-LaunchLog([datetime]$started) {
	if (-not (Test-Path $editorLog)) { return @() }
	$from = $started.AddSeconds(-2)
	$lines = foreach ($line in Get-Content $editorLog) {
		if ($line -match '^(\d{4}/\d\d/\d\d \d\d:\d\d:\d\d\.\d+)\s+(.*)$') {
			$time = [datetime]::ParseExact($matches[1], "yyyy/MM/dd HH:mm:ss.FFFF", $null)
			if ($time -ge $from) { [pscustomobject]@{ Time = $time; Text = $matches[2] } }
		}
	}
	return @($lines)
}

function Seconds($lines, [string]$pattern) {
	$hit = $lines | Where-Object { $_.Text -match $pattern } | Select-Object -Last 1
	if ($hit -and $hit.Text -match $pattern) { return [double]$matches[1] }
	return $null
}

function Measure-Once([string]$label, [int]$index) {
	$env:SBOX_FSPROXY = if ($label -eq "before") { "count" } else { "1" }
	$env:SBOX_FSPROXY_SNAPSHOT = "1"
	if ($Diag) { $env:SBOX_FSPROXY_DIAG = "1" }
	$process = Start-Process (Join-Path $GameDir "sbox-dev.exe") -ArgumentList "-project", "`"$Project`"" `
		-WorkingDirectory $GameDir -PassThru
	Remove-Item Env:SBOX_FSPROXY, Env:SBOX_FSPROXY_SNAPSHOT, Env:SBOX_FSPROXY_DIAG -ErrorAction SilentlyContinue
	$started = $process.StartTime

	$deadline = $started.AddSeconds($TimeoutSec)
	$ready = $null
	$lines = $null
	while (-not $ready -and (Get-Date) -lt $deadline -and -not $process.HasExited) {
		Start-Sleep -Milliseconds 500
		$lines = Get-LaunchLog $started
		if ($lines) { $ready = $lines | Where-Object { $_.Text -match 'Bootstrap Init Done' } | Select-Object -First 1 }
	}
	Start-Sleep -Seconds 3 # let the proxy's stats file catch up
	$snapshot = Join-Path $GameDir "logs/filesystem_proxy_$($process.Id).txt"
	if (-not $process.HasExited) { $process.CloseMainWindow() | Out-Null }
	if (-not $process.WaitForExit(20000)) { $process.Kill(); $process.WaitForExit() }
	if (-not $ready) { throw "$label run $index never logged 'Bootstrap Init Done' within $TimeoutSec s" }

	$lines | ForEach-Object { "{0:yyyy/MM/dd HH:mm:ss.ffff}`t{1}" -f $_.Time, $_.Text } |
		Set-Content (Join-Path $out "$label-$index.sbox-dev.log")
	$stats = Join-Path $out "$label-$index.proxy.txt"
	if (Test-Path $snapshot) { Move-Item $snapshot $stats -Force }

	$lookups = $null; $lookupMs = $null; $answered = $null
	if (Test-Path $stats) {
		$total = Get-Content $stats | Where-Object { $_ -match '^total: (\d+) lookups taking ([\d.]+) ms, (\d+) answered' }
		if ($total -and $total -match '^total: (\d+) lookups taking ([\d.]+) ms, (\d+) answered') {
			$lookups = [long]$matches[1]; $lookupMs = [double]$matches[2]; $answered = [long]$matches[3]
		}
	}

	$r = [pscustomobject]@{
		Label = $label
		Run = $index
		ReadySec = [math]::Round(($ready.Time - $started).TotalSeconds, 1)
		AssetSystemSec = Seconds $lines 'AssetSystem initialized in ([\d.]+) seconds'
		DependenciesSec = Seconds $lines 'dependency data propagated in ([\d.]+)s'
		ShadersSec = Seconds $lines 'Compiling shaders took ([\d.]+)s'
		AccountSec = Seconds $lines 'Account information took ([\d.]+)s'
		Lookups = $lookups
		LookupSec = if ($lookupMs) { [math]::Round($lookupMs / 1000, 1) } else { $null }
		Answered = $answered
	}
	$compiles = $lines | Where-Object { $_.Text -match 'Content \S+: (\d+) compiles, (\d+) failed' } | Select-Object -Last 1
	if ( $compiles -and $compiles.Text -match 'Content \S+: (\d+) compiles, (\d+) failed' ) { $r | Add-Member Compiles ([int]$matches[1]); $r | Add-Member Failed ([int]$matches[2]) }
	Write-Host ("{0,-6} run {1}: ready {2} s | {9} compiles | asset system {3} s, dependencies {4} s, shaders {5} s | {6} lookups, {7} s in lookups, {8} from cache" -f `
		$label, $index, $r.ReadySec, $r.AssetSystemSec, $r.DependenciesSec, $r.ShadersSec, $lookups, $r.LookupSec, $answered, $r.Compiles)
	return $r
}

$labels = if ($Which -eq "both") { @("before", "after") } else { @($Which) }
if ($Cold) {
	if (Test-Path $backup) { throw "$backup already exists: a previous cold run didn't finish restoring. Check it and restore or remove it." }
	try {
		$first = $true
		$results = for ($i = 1; $i -le $Runs; $i++) {
			foreach ($label in $labels) {
				Clear-Compiled $first
				$first = $false
				Measure-Once $label $i
			}
		}
	} finally {
		Restore-Compiled
	}
} else {
	Measure-Once "warmup" 0 | Out-Null
	$results = for ($i = 1; $i -le $Runs; $i++) {
		foreach ($label in $labels) { Measure-Once $label $i }
	}
}
$results | ConvertTo-Json | Set-Content (Join-Path $out "runs.json")
$results | Format-Table -AutoSize
Write-Host "Saved to $out"
