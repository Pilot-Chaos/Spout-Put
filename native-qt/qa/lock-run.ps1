param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('build', 'ctest', 'lint')]
    [string]$Name,

    [Parameter(Mandatory = $true)]
    [string]$Command
)

# Serialise build/test commands that share native-qt/build across concurrent agent tasks.
# The mutex is per-machine and per-category; a task waiting here is safer than two Ninja
# processes racing over the same output files.
$mutexName = "Global\SpoutPutReceiver-$Name"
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
