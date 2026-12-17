param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('build', 'ctest', 'lint', 'ffmpeg')]
    [string]$Name,

    [Parameter(Mandatory = $true)]
    [string]$Command
)

# Serialise build/test commands that share native-qt/build across concurrent agent tasks.
# build and ctest share ONE mutex: a test running binaries out of bin/ must not overlap a relink,
# or Windows gives LNK1104/C1083 and the test silently runs a stale binary. Lint keeps its own
# lock so it can still run alongside a long build without serialising on it.
$lockCategory = if ($Name -eq 'lint') { 'lint' } else { 'buildtest' }
$mutexName = "Global\SpoutPutReceiver-$lockCategory"

# This environment denies child processes writes under the process %TEMP% (shell writes work,
# but QTemporaryDir/ffmpeg children get Permission denied). Point TMP/TEMP at a workspace path
# before spawning the command so tests and helper processes share a writable temp directory.
$repoRoot = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$workspaceTemp = Join-Path $repoRoot 'untracked\tmp'
New-Item -ItemType Directory -Force $workspaceTemp | Out-Null
$env:TEMP = $workspaceTemp
$env:TMP = $workspaceTemp
$mutex = New-Object System.Threading.Mutex($false, $mutexName)

$acquired = $false
$exitCode = 0
try {
    try {
        $acquired = $mutex.WaitOne([TimeSpan]::FromMinutes(45))
    } catch [System.Threading.AbandonedMutexException] {
        # The previous owner died while holding the mutex. WaitOne has granted it to us,
        # so continue instead of reporting a misleading timeout.
        $acquired = $true
        Write-Warning "Previous lock owner abandoned $mutexName; continuing"
    }

    if (-not $acquired) {
        Write-Error "Timed out after 45 minutes waiting for $mutexName"
        $exitCode = 75
    } else {
        # cmd /c, not `&` or Start-Process: the command lines in the QA docs are written for cmd
# (backslash paths, `&&`), and PowerShell 5.1 escapes a native argument here, so embedded double
# quotes are not preserved. Keep -Command to a simple line; see qa/README.md.
cmd /c $Command
        $exitCode = $LASTEXITCODE
    }
} catch {
    Write-Error $_
    $exitCode = 1
} finally {
    if ($acquired) {
        $mutex.ReleaseMutex()
    }
    $mutex.Dispose()
}

exit $exitCode
