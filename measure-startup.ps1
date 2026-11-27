# Before/after for sbox.exe starting to the menu, from the proxy's own counters. Each round launches the game twice:
#   before  the proxy with SBOX_FSPROXY=count: Valve's lookups unchanged, every one counted and timed
#   after   the proxy with the cache on
# Each launch runs for $RunSec, then is closed through its window so the proxy logs, at exit: how many lookups it saw,
# the time spent in them (summed over threads), and lookups per second since process start. "Lookups done" is the
# second by which 99% of them had happened.
# (data/startup-profile.json and the game log can't time this: this engine build never writes the profile, and the
# log has no line for the menu being ready.) Results go to results/filesystem-proxy/<run-id>/. Close s&box first.
param(
	[int]$Runs = 3,
	[string]$GameDir = "C:/path/to/game",
	[int]$RunSec = 50
)
$ErrorActionPreference = "Stop"

$runId = (Get-Date -Format "yyyyMMdd-HHmmss") + "-startup"
$out = Join-Path $PSScriptRoot "../../results/filesystem-proxy/$runId"
New-Item -ItemType Directory -Force $out | Out-Null
$out = (Resolve-Path $out).Path
$proxyLog = Join-Path $GameDir "logs/filesystem_proxy.log"

& (Join-Path $PSScriptRoot "install.ps1") -GameDir $GameDir | Out-Null

function Measure-Once([string]$label, [int]$index) {
	$skip = if (Test-Path $proxyLog) { (Get-Content $proxyLog).Count } else { 0 }
	if ($label -eq "before") { $env:SBOX_FSPROXY = "count" }
	$process = Start-Process (Join-Path $GameDir "sbox.exe") -WorkingDirectory $GameDir -PassThru
	Remove-Item Env:SBOX_FSPROXY -ErrorAction SilentlyContinue

	Start-Sleep -Seconds $RunSec
	$process.CloseMainWindow() | Out-Null
	if (-not $process.WaitForExit(30000)) {
		$process.Kill()
		$process.WaitForExit()
	}

	$lines = @(Get-Content $proxyLog | Select-Object -Skip $skip)
	$lines | Set-Content (Join-Path $out "$label-$index.log")
	$exit = $lines | Where-Object { $_ -match 'exit: (\d+) lookups taking ([\d.]+) ms; (\d+) answered' } | Select-Object -Last 1
	$timeline = $lines | Where-Object { $_ -match 'lookups per second since process start: ([\d ]+)$' } | Select-Object -Last 1
	if (-not $exit -or -not $timeline) { throw "$label run $index logged no exit stats (did the game exit cleanly?)" }

	$null = $exit -match 'exit: (\d+) lookups taking ([\d.]+) ms; (\d+) answered'
	$lookups = [long]$matches[1]; $ms = [double]$matches[2]; $answered = [long]$matches[3]
	$null = $timeline -match 'start: ([\d ]+)$'
	$perSecond = @($matches[1].Trim() -split ' ' | ForEach-Object { [long]$_ })
	$total = ($perSecond | Measure-Object -Sum).Sum
	$sum = 0; $done = 0
	for ($s = 0; $s -lt $perSecond.Count; $s++) {
		$sum += $perSecond[$s]
		if ($sum -ge 0.99 * $total) { $done = $s + 1; break }
	}

	$r = [pscustomobject]@{ Label = $label; Run = $index; Lookups = $lookups; LookupMs = $ms; Answered = $answered; DoneSec = $done }
	Write-Host ("{0,-6} run {1}: {2} lookups, {3} ms in lookups, {4} answered from the cache, 99% done by {5} s" -f `
		$label, $index, $lookups, $ms, $answered, $done)
	return $r
}

Measure-Once "warmup" 0 | Out-Null
$results = for ($i = 1; $i -le $Runs; $i++) {
	Measure-Once "before" $i
	Measure-Once "after" $i
}
$results | ConvertTo-Json | Set-Content (Join-Path $out "runs.json")

function Median($values) {
	$sorted = @($values | Sort-Object)
	$n = $sorted.Count
	if ($n % 2) { return $sorted[[int][math]::Floor($n / 2)] }
	return ($sorted[$n / 2 - 1] + $sorted[$n / 2]) / 2
}
$summary = foreach ($label in "before", "after") {
	$r = @($results | Where-Object Label -eq $label)
	[pscustomobject]@{
		Label = $label
		Lookups = Median ($r | ForEach-Object Lookups)
		LookupMs = Median ($r | ForEach-Object LookupMs)
		Answered = Median ($r | ForEach-Object Answered)
		DoneSec = Median ($r | ForEach-Object DoneSec)
	}
}
$summary | ConvertTo-Json | Set-Content (Join-Path $out "medians.json")
$summary | Format-Table -AutoSize
Write-Host "Saved to $out"
