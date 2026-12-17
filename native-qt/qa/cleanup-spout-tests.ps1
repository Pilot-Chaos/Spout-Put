<#
.SYNOPSIS
Stops leaked test-helper processes that make SpoutCaptureTest flake, make the
next link fail with LNK1104 on test_spout_capture.exe, and block the app build's
FFmpeg staging into build/bin/ffmpeg.

.DESCRIPTION
Only these image names are ever considered:
  * test_spout_capture.exe
  * test_spout_receiver_sender.exe
  * spout_test_sender.exe
  * ffmpeg_encoder_stall_helper.exe
  * ffmpeg_probe_hang_helper.exe

Anything else - in particular the installed spout-put.exe - is never enumerated
and never stopped. Only processes whose executable lives under this worktree's
root are considered, so a test running in another worktree on the same machine
is left alone. The caller's own PID and all of its ancestors are skipped, so
running this from a wrapper (ctest, a build script, an agent shell) cannot kill
the thing that launched it.

The two FFmpeg helpers are test doubles: a leaked one keeps its image open, which
blocks the post-build staging of build/bin/ffmpeg ("Error removing directory
.../build/bin/ffmpeg") exactly as a leaked test_spout_capture.exe blocks the next
link.

Each candidate's PID, image name and path are printed before it is stopped, then
a summary is printed. Exit code 0 means no target process is left running; 1
means something survived the wait or could not be inspected.

.PARAMETER DryRun
Print what would be stopped without stopping anything.

.PARAMETER TimeoutSeconds
How long to wait for a stopped process to actually exit. Default 5.

.PARAMETER ExcludeProcessId
Extra PIDs to protect (besides the caller and its ancestors).

.PARAMETER WorktreeRoot
Only stop processes whose executable is under this directory. Defaults to the
repository/worktree that contains this script, so another worktree's tests are
not touched.

.EXAMPLE
./cleanup-spout-tests.ps1

.EXAMPLE
./cleanup-spout-tests.ps1 -DryRun
#>
[CmdletBinding()]
param(
    [switch]$DryRun,
    [int]$TimeoutSeconds = 5,
    [int[]]$ExcludeProcessId = @(),
    [string]$WorktreeRoot = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ([string]::IsNullOrWhiteSpace($WorktreeRoot)) {
    # native-qt/qa -> native-qt -> repository/worktree root.
    $WorktreeRoot = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
}
if (-not (Test-Path -LiteralPath $WorktreeRoot -PathType Container)) {
    throw "WorktreeRoot is not a directory: $WorktreeRoot"
}
# Resolve against PowerShell's current location; [System.IO.Path]::GetFullPath would use the .NET
# process current directory, which cd/Set-Location does not update, broadening the kill scope.
$WorktreeRoot = (Resolve-Path -LiteralPath $WorktreeRoot).Path.TrimEnd([char[]]@('\', '/'))

function Test-ProcessUnderWorktree {
    param([string]$ExecutablePath)
    if ([string]::IsNullOrWhiteSpace($ExecutablePath)) {
        return $false
    }
    try {
        $path = [System.IO.Path]::GetFullPath($ExecutablePath)
    } catch {
        return $false
    }
    return $path.StartsWith($WorktreeRoot + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase)
}

$TargetNames = @(
    'test_spout_capture.exe',
    'test_spout_receiver_sender.exe',
    'spout_test_sender.exe',
    'ffmpeg_encoder_stall_helper.exe',
    'ffmpeg_probe_hang_helper.exe'
)

function Get-ParentProcessId {
    param([int]$ProcessId)
    try {
        $parent = Get-CimInstance Win32_Process -Filter "ProcessId=$ProcessId" -ErrorAction Stop
        if ($parent -and $parent.ParentProcessId) { return [int]$parent.ParentProcessId }
    } catch {
        # Process already gone or inaccessible: no further ancestors are known.
    }
    return 0
}

# The caller and every ancestor up to the root must survive this script.
$protected = New-Object 'System.Collections.Generic.HashSet[int]'
$cursor = $PID
$guard = 0
while ($cursor -gt 0 -and $guard -lt 64) {
    [void]$protected.Add($cursor)
    $cursor = Get-ParentProcessId -ProcessId $cursor
    $guard++
}
foreach ($extra in $ExcludeProcessId) {
    if ($extra -gt 0) { [void]$protected.Add([int]$extra) }
}

Write-Host ("cleanup-spout-tests: caller PID {0}, protecting PIDs: {1}" -f
    $PID, (($protected | Sort-Object) -join ', '))
Write-Host ("cleanup-spout-tests: worktree root: {0}" -f $WorktreeRoot)

$filter = ($TargetNames | ForEach-Object { "Name='$_'" }) -join ' OR '
$candidates = @(Get-CimInstance Win32_Process -Filter $filter -ErrorAction Stop)

$candidates = @($candidates | Where-Object {
        # Defensive: the filter is an exact-name match, but never act on a name
        # outside the allow list, never on a protected PID, and never on a
        # process outside this worktree (another task's CTest may be using the
        # same image name). A process whose path cannot be read is left alone.
        $TargetNames -contains $_.Name -and
        -not $protected.Contains([int]$_.ProcessId) -and
        (Test-ProcessUnderWorktree -ExecutablePath $_.ExecutablePath)
    })

if ($candidates.Count -eq 0) {
    Write-Host 'nothing to stop: no leaked Spout test process from this worktree is running.'
    exit 0
}

Write-Host ("found {0} candidate process(es):" -f $candidates.Count)
foreach ($proc in $candidates) {
    $path = if ($proc.ExecutablePath) { $proc.ExecutablePath } else { 'path unavailable' }
    Write-Host ("  PID {0,6}  {1}  {2}" -f $proc.ProcessId, $proc.Name, $path)
}

if ($DryRun) {
    Write-Host 'dry run: no process was stopped.'
    exit 0
}

$stopFailed = @()
foreach ($proc in $candidates) {
    try {
        Stop-Process -Id $proc.ProcessId -Force -ErrorAction Stop
        Write-Host ("  stopped PID {0} ({1})" -f $proc.ProcessId, $proc.Name)
    } catch {
        if (Get-Process -Id $proc.ProcessId -ErrorAction SilentlyContinue) {
            Write-Host ("  FAILED to stop PID {0}: {1}" -f $proc.ProcessId, $_.Exception.Message)
            $stopFailed += $proc.ProcessId
        } else {
            # Vanished between enumeration and Stop-Process: already gone, not a failure.
            Write-Host ("  PID {0} ({1}) had already exited" -f $proc.ProcessId, $proc.Name)
        }
    }
}

# Wait for the stops to take effect.
$deadline = (Get-Date).AddSeconds([Math]::Max(1, $TimeoutSeconds))
$remaining = @($candidates | Where-Object { Get-Process -Id $_.ProcessId -ErrorAction SilentlyContinue })
while ($remaining.Count -gt 0 -and (Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 250
    $remaining = @($remaining | Where-Object { Get-Process -Id $_.ProcessId -ErrorAction SilentlyContinue })
}

if ($remaining.Count -gt 0) {
    Write-Host ("summary: {0} candidate(s), stopped {1}, STILL RUNNING {2}: {3}" -f
        $candidates.Count,
        ($candidates.Count - $remaining.Count),
        $remaining.Count,
        (($remaining | ForEach-Object { $_.ProcessId }) -join ', '))
    Write-Host ("hint: a surviving test process may need the same integrity level; re-run elevated or close it by hand. failures: {0}" -f
        (($stopFailed) -join ', '))
    exit 1
}

Write-Host ("summary: {0} candidate(s), {1} stopped, 0 left running." -f
    $candidates.Count, $candidates.Count)
exit 0
