# Runs transfer_benchmark on two dedicated VHDX volumes, remounting both before every round to discard their cache.
# Needs an elevated prompt: creating, mounting and dismounting a virtual disk is administrative.
# What to verify before trusting the numbers: doc/testing.md, "Transfer benchmark".

[CmdletBinding(PositionalBinding = $false)]
param(
	# The volume the files are read from; mounted read-only while measuring
	[Parameter(Mandatory)]
	[string]$SourceVhdx,

	# The volume holding the compared copies and receiving the copies; on another physical disk, as a real transfer would be
	[Parameter(Mandatory)]
	[string]$DestinationVhdx,

	# Creates each missing VHDX and generates the files
	[switch]$Setup,

	# Separate runs of the benchmark, each of -Rounds rounds
	[int]$Passes = 0,

	[int]$Rounds = 2,

	# Appends every sample to this file
	[string]$Log = '',

	# Remounts both VHDX and prints the source root, then the destination root: the benchmark runs this before every round
	[switch]$Remount,

	[ValidateSet('release', 'debug')]
	[string]$Configuration = 'release',

	# Passed on to the benchmark, e.g. --variants copy-staged,copy-uncached or --sets 512m
	[Parameter(ValueFromRemainingArguments)]
	[string[]]$BenchmarkArguments = @()
)

$ErrorActionPreference = 'Stop'

function Fail([string]$message)
{
	[Console]::Error.WriteLine($message)
	exit 2
}

$principal = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { Fail 'Run this from an elevated prompt.' }
if (-not $Remount -and -not $Setup -and $Passes -le 0) { Fail 'Nothing to do: pass -Setup, -Passes N, or both.' }

# diskpart and the Storage cmdlets both need absolute paths
$SourceVhdx = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($SourceVhdx)
$DestinationVhdx = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($DestinationVhdx)

# The letter can change from one mount to the next, and appears shortly after the mount returns
function Get-VolumeRoot([string]$vhdx)
{
	for ($attempt = 0; $attempt -lt 50; ++$attempt)
	{
		$partition = Get-DiskImage -ImagePath $vhdx | Get-Disk | Get-Partition | Where-Object { [int][char]$_.DriveLetter -ne 0 } | Select-Object -First 1
		if ($partition) { return "$($partition.DriveLetter):\" }
		Start-Sleep -Milliseconds 100
	}
	Fail "$vhdx has no volume with a drive letter"
}

function Mount-Vhdx([string]$vhdx, [string]$access)
{
	if (-not (Get-DiskImage -ImagePath $vhdx).Attached) { Mount-DiskImage -ImagePath $vhdx -Access $access | Out-Null }
	return Get-VolumeRoot $vhdx
}

function Dismount-Vhdx([string]$vhdx)
{
	if ((Get-DiskImage -ImagePath $vhdx).Attached) { Dismount-DiskImage -ImagePath $vhdx | Out-Null }
}

function New-BenchmarkVhdx([string]$vhdx)
{
	New-Item -ItemType Directory -Force -Path (Split-Path $vhdx -Parent) | Out-Null
	$diskpartScript = [IO.Path]::GetTempFileName()
	try
	{
		# Fixed size: an expanding file grows wherever the host has room, and seeks within it would be measured too.
		# 10 GB holds a --variants subset: every Windows variant together needs 11.6 GB per volume.
		Set-Content -Path $diskpartScript -Encoding Ascii -Value @(
			"create vdisk file=`"$vhdx`" maximum=10240 type=fixed"
			"select vdisk file=`"$vhdx`""
			'attach vdisk'
			'create partition primary'
			'format fs=ntfs quick label=TransferBench'
			'assign'
		)
		$output = diskpart /s $diskpartScript
		if ($LASTEXITCODE -ne 0) { Fail "diskpart failed to create $vhdx`n$($output -join "`n")" }
	}
	finally { Remove-Item $diskpartScript }
}

if ($Remount)
{
	# Dismounting discards everything cached for the volume. The source is read-only, so that reading it writes nothing back.
	Dismount-Vhdx $SourceVhdx
	Dismount-Vhdx $DestinationVhdx
	Mount-Vhdx $SourceVhdx 'ReadOnly'
	Mount-Vhdx $DestinationVhdx 'ReadWrite'
	exit 0
}

$moduleRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path

# The benchmark needs the Qt DLLs; the kit is found the way run_tests.ps1 finds it
if (-not $env:QT_ROOT_DIR)
{
	$localEnvironment = Join-Path $moduleRoot 'scripts\local-env.ps1'
	if (Test-Path $localEnvironment) { . $localEnvironment }
}
if (-not $env:QT_ROOT_DIR) { Fail 'QT_ROOT_DIR is not set: set it to the Qt kit directory, or set it in a git-ignored scripts\local-env.ps1.' }
$env:PATH = (Join-Path $env:QT_ROOT_DIR 'bin') + ';' + $env:PATH

$benchmark = Join-Path $moduleRoot "..\bin\$Configuration\transfer_benchmark.exe"
if (-not (Test-Path $benchmark)) { Fail "$benchmark is not built: run_tests.bat -BuildOnly builds it." }

if ($Setup)
{
	foreach ($vhdx in $SourceVhdx, $DestinationVhdx)
	{
		if (-not (Test-Path $vhdx)) { New-BenchmarkVhdx $vhdx }
	}

	# An interrupted pass leaves the source attached read-only
	Dismount-Vhdx $SourceVhdx
	Dismount-Vhdx $DestinationVhdx
	$roots = @(Mount-Vhdx $SourceVhdx 'ReadWrite'; Mount-Vhdx $DestinationVhdx 'ReadWrite')
	foreach ($root in $roots)
	{
		# Windows Search reading the files after a mount would warm the cache before the round
		$volume = Get-CimInstance Win32_Volume -Filter "DriveLetter='$($root.Substring(0, 2))'"
		Set-CimInstance -InputObject $volume -Property @{ IndexingEnabled = $false }
	}

	& $benchmark --generate @BenchmarkArguments $roots[0] $roots[1]
	if ($LASTEXITCODE -ne 0) { Fail 'Generating the files failed' }

	Dismount-Vhdx $SourceVhdx
	Dismount-Vhdx $DestinationVhdx
}

if ($Passes -gt 0)
{
	foreach ($vhdx in $SourceVhdx, $DestinationVhdx)
	{
		if (-not (Test-Path $vhdx)) { Fail "$vhdx does not exist: -Setup creates it." }
	}

	# The same PowerShell runs the remounts.
	# One --remount per argument: Windows PowerShell mangles the embedded quotes a single command line would need.
	$shell = (Get-Process -Id $PID).Path
	$remountCommand = @($shell, '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $PSCommandPath, '-Remount', '-SourceVhdx', $SourceVhdx, '-DestinationVhdx', $DestinationVhdx)
	$remountArguments = @($remountCommand | ForEach-Object { "--remount=$_" })
	# @() around the if: a lone string would otherwise splat as one argument per character
	$logArguments = @(if ($Log) { "--log=$($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Log))" })

	for ($pass = 1; $pass -le $Passes; ++$pass)
	{
		Write-Host "Pass $pass of $Passes"
		& $benchmark --rounds $Rounds @remountArguments @logArguments @BenchmarkArguments
		if ($LASTEXITCODE -ne 0) { Fail "The benchmark failed in pass $pass" }
	}

	Dismount-Vhdx $SourceVhdx
	Dismount-Vhdx $DestinationVhdx
}
