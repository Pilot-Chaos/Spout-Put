#Requires -Version 5.1
<#
.SYNOPSIS
    Run clang-tidy over every 0.3 receiver source and report a baseline.

.DESCRIPTION
    Minimal, advisory lint gate for the native VDO.Ninja receiver. It runs the
    LLVM that ships with Visual Studio 18 (nothing is installed) and calls
    tools/vs18-env.cmd first: the compile database's entries invoke cl.exe, and
    the MSVC and vcpkg Qt include trees only resolve inside the Visual Studio
    build environment.

    The default run lints every .cpp under native-qt/src/receiver, discovered by
    glob rather than from a list: a source added to that directory is covered
    before anyone remembers to edit this script. A clean run therefore means the
    whole receiver was linted, not a hand-maintained subset of it.

    native-qt/.clang-tidy sets no WarningsAsErrors, so findings are reported and
    the script still exits 0. A non-zero exit means the lint could not run (no
    compile database, or a source outside it) - never merely that it found
    something.

.PARAMETER BuildDir
    CMake build directory, relative to native-qt or absolute. Default: build.

.PARAMETER Sources
    Optional explicit source list, relative to native-qt or absolute. Default:
    every *.cpp under src/receiver.

.PARAMETER OutFile
    Optional path to also write the full report to.

.PARAMETER ClangTidyPath
    clang-tidy.exe to run. Default: the LLVM bundled with Visual Studio 18.
#>
param(
    [string]$BuildDir = "build",
    [string[]]$Sources = @(),
    [string]$OutFile = "",
    [string]$ClangTidyPath = "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin\clang-tidy.exe"
)

$ErrorActionPreference = "Stop"

$nativeQtRoot = Split-Path -Parent $PSScriptRoot
$repoRoot = Split-Path -Parent $nativeQtRoot

# The default -ClangTidyPath is this machine's Community install. Elsewhere the LLVM component can be
# in Build Tools, Professional or Enterprise, so ask vswhere for the instance and reuse its layout
# before giving up; an explicit -ClangTidyPath still wins because the default is what gets replaced.
if (-not (Test-Path -LiteralPath $ClangTidyPath)) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $installation = & $vswhere -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
            -property installationPath 2>$null
        if ($installation) {
            $candidate = Join-Path $installation 'VC\Tools\Llvm\x64\bin\clang-tidy.exe'
            if (Test-Path -LiteralPath $candidate) {
                $ClangTidyPath = $candidate
            }
        }
    }
    if (-not (Test-Path -LiteralPath $ClangTidyPath)) {
        throw "clang-tidy not found at $ClangTidyPath; pass -ClangTidyPath"
    }
}

function Resolve-UnderNativeQt([string]$Path) {
    if ([System.IO.Path]::IsPathRooted($Path)) {
        # A rooted path that does not exist must fall through to the caller's message. Letting
        # Resolve-Path throw here replaces "Build directory not found: ..." with a raw provider
        # error and skips the cleanup that follows.
        if (-not (Test-Path -LiteralPath $Path)) {
            return $null
        }
        return (Resolve-Path -LiteralPath $Path).Path
    }
    $candidate = Join-Path $nativeQtRoot $Path
    if (-not (Test-Path -LiteralPath $candidate)) {
        return $null
    }
    return (Resolve-Path -LiteralPath $candidate).Path
}

$buildPath = Resolve-UnderNativeQt $BuildDir
if (-not $buildPath) {
    throw "Build directory not found: $BuildDir"
}
$compileDatabase = Join-Path $buildPath "compile_commands.json"
if (-not (Test-Path -LiteralPath $compileDatabase)) {
    Write-Host "No compile database at $compileDatabase" -ForegroundColor Yellow
    $buildArg = if ([System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { "native-qt/$BuildDir" }
    Write-Host ""
    Write-Host "Configure once (from the repository root) and re-run:"
    Write-Host ""
    Write-Host "  cmake -S native-qt -B $buildArg -G Ninja ``" -ForegroundColor Cyan
    Write-Host "        -DCMAKE_BUILD_TYPE=Release ``" -ForegroundColor Cyan
    Write-Host "        -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ``" -ForegroundColor Cyan
    Write-Host "        -DCMAKE_EXPORT_COMPILE_COMMANDS=ON" -ForegroundColor Cyan
    Write-Host ""
    Write-Host "native-qt/CMakeLists.txt already sets CMAKE_EXPORT_COMPILE_COMMANDS ON (line 13);"
    Write-Host "the flag is repeated on the command line so the configure that produced this"
    Write-Host "directory cannot silently omit the database."
    exit 2
}

$envCmd = Join-Path $nativeQtRoot "tools\vs18-env.cmd"
if (-not (Test-Path -LiteralPath $envCmd)) {
    throw "Visual Studio environment script not found: $envCmd"
}
if (-not (Test-Path -LiteralPath $ClangTidyPath)) {
    throw "clang-tidy not found: $ClangTidyPath"
}

$database = Get-Content -LiteralPath $compileDatabase -Raw | ConvertFrom-Json
$databaseFiles = @($database | ForEach-Object { $_.file -replace '\\', '/' })

if ($Sources.Count -eq 0) {
    # Every .cpp in src/receiver, by glob: a new receiver source joins the gate
    # by existing. The previous fixed three-file list is how the RTP pipeline
    # (rtp_reorder, receive_media_pipeline, packed_alpha_protocol) ended up
    # outside a "clean" lint run.
    $receiverDir = Join-Path $nativeQtRoot "src/receiver"
    if (-not (Test-Path -LiteralPath $receiverDir)) {
        throw "Receiver source directory not found: $receiverDir"
    }
    $Sources = @(Get-ChildItem -LiteralPath $receiverDir -Filter *.cpp |
        Sort-Object -Property Name |
        ForEach-Object { "src/receiver/$($_.Name)" })
    if ($Sources.Count -eq 0) {
        throw "No receiver sources found under $receiverDir"
    }
    # The support bundle is receiver code that lives under src/diagnostics, so the
    # receiver glob cannot reach it and it silently stayed out of the gate.
    $supportBundle = Join-Path $nativeQtRoot "src/diagnostics/support_bundle.cpp"
    if (Test-Path -LiteralPath $supportBundle) {
        $Sources += "src/diagnostics/support_bundle.cpp"
    }
    # Same reasoning again: the worker drives VdoSignaling for the viewer role, so the
    # signalling source is receiver code that happens to live under src/signaling. It
    # sat outside the gate until an external review noticed nothing linted it.
    $signaling = Join-Path $nativeQtRoot "src/signaling/vdo_signaling.cpp"
    if (Test-Path -LiteralPath $signaling) {
        $Sources += "src/signaling/vdo_signaling.cpp"
    }
    foreach ($uiSource in @("src/ui/receive_card.cpp", "src/ui/receive_tab.cpp")) {
        if (Test-Path -LiteralPath (Join-Path $nativeQtRoot $uiSource)) {
            $Sources += $uiSource
        }
    }
}

# VdoSignaling is compiled by the app targets *and* by the lifecycle test, whose compile-database
# entry puts tests/signaling_lifecycle first on the include path. That directory holds a hand-written
# rtc/rtc.hpp stub, and clang-tidy can pick that entry, where the stub raises a
# clang-diagnostic-error and fails the whole run. Hand clang-tidy a database without the stub entries
# so the real headers win; the copy lives in the temp directory and the build tree is untouched.
$tidyDatabase = $buildPath
$stubEntries = @($database | Where-Object { $_.command -match 'signaling_lifecycle' })
try {
    $tidyDatabaseTemp = ""
    if ($stubEntries.Count -gt 0) {
        $tidyDatabaseTemp = Join-Path ([System.IO.Path]::GetTempPath()) ("versus-lint-" + [guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Path $tidyDatabaseTemp -Force | Out-Null
        # Serialise entry by entry: the QA gate invokes this script through `powershell`, which is Windows
        # PowerShell 5.1 even where pwsh 7 is installed, and 5.1 has no -AsArray. The result must also
        # stay an array when only one entry survives the filter.
        $keptEntries = @($database | Where-Object { $_.command -notmatch 'signaling_lifecycle' })
        $keptJson = ($keptEntries | ForEach-Object { $_ | ConvertTo-Json -Depth 6 -Compress }) -join ","
        Set-Content -LiteralPath (Join-Path $tidyDatabaseTemp 'compile_commands.json') `
            -Value ("[" + $keptJson + "]") -Encoding UTF8
        $tidyDatabase = $tidyDatabaseTemp
    }

    # clang-tidy's own stdout/stderr are redirected, so cmd.exe must be driven
    # through the .NET process API: the command line starts with a quoted path and
    # needs cmd's outer-quote rule, which Start-Process re-quotes out of shape.
    function Invoke-ClangTidy([string]$SourcePath, [string]$SourceArg) {
        $line = '"{0}" "{1}" -p "{2}" "{3}"' -f $envCmd, $ClangTidyPath, $tidyDatabase, $SourcePath

        $startInfo = New-Object System.Diagnostics.ProcessStartInfo
        $startInfo.FileName = "cmd.exe"
        $startInfo.Arguments = '/c "' + $line + '"'
        $startInfo.WorkingDirectory = $nativeQtRoot
        $startInfo.RedirectStandardOutput = $true
        $startInfo.RedirectStandardError = $true
        $startInfo.UseShellExecute = $false
        $startInfo.CreateNoWindow = $true

        $process = [System.Diagnostics.Process]::Start($startInfo)
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        $process.WaitForExit()

        return [pscustomobject]@{
            Source   = $SourceArg
            ExitCode = $process.ExitCode
            Output   = @(($stdout.Result + $stderr.Result) -split "`r?`n")
        }
    }

    $report = New-Object System.Collections.Generic.List[string]
    $results = New-Object System.Collections.Generic.List[object]
    $failed = $false

    $report.Add("# clang-tidy receiver baseline")
    $report.Add("# clang-tidy: $ClangTidyPath")
    $report.Add("# compile database: $compileDatabase")
    $report.Add("# sources: $($Sources -join ', ')")
    $report.Add("")

    foreach ($sourceArg in $Sources) {
        $sourcePath = Resolve-UnderNativeQt $sourceArg
        if (-not $sourcePath) {
            $report.Add("## $sourceArg")
            $report.Add("MISSING: file not found")
            $report.Add("")
            $failed = $true
            continue
        }

        $normalized = $sourcePath -replace '\\', '/'
        $inDatabase = $databaseFiles -contains $normalized
        if (-not $inDatabase) {
            $report.Add("## $sourceArg")
            $report.Add("MISSING FROM COMPILE DATABASE: re-run the configure command above, then re-run this script.")
            $report.Add("")
            $failed = $true
            continue
        }

        Write-Host "clang-tidy $sourceArg"
        $result = Invoke-ClangTidy -SourcePath $sourcePath -SourceArg $sourceArg
        $warnings = @($result.Output | Where-Object { $_ -match ': warning: ' })
        $errors = @($result.Output | Where-Object { $_ -match ': error: |Error while processing' })

        $report.Add("## $sourceArg")
        $report.AddRange([string[]]$result.Output)
        $report.Add("")

        if ($result.ExitCode -ne 0 -or $errors.Count -gt 0) {
            $failed = $true
        }

        $results.Add([pscustomobject]@{
            Source   = $sourceArg
            ExitCode = $result.ExitCode
            Warnings = $warnings.Count
            Errors   = $errors.Count
            Checks   = @($warnings | ForEach-Object { if ($_ -match '\[([^\]]+)\]$') { $matches[1] } } | Sort-Object -Unique)
        })
    }

    $report.Add("## Summary")
    $total = 0
    foreach ($result in $results) {
        $report.Add(("{0}: {1} warning(s)" -f $result.Source, $result.Warnings))
        $total += $result.Warnings
        foreach ($check in $result.Checks) {
            $report.Add("  - $check")
        }
    }
    $report.Add("Total: $total warning(s)")
    $report.Add("")

    $report | ForEach-Object { Write-Host $_ }

    if ($OutFile) {
        $outPath = $OutFile
        if (-not [System.IO.Path]::IsPathRooted($outPath)) {
            $outPath = Join-Path $repoRoot $outPath
        }
        $outDir = Split-Path -Parent $outPath
        if ($outDir -and -not (Test-Path -LiteralPath $outDir)) {
            New-Item -ItemType Directory -Path $outDir -Force | Out-Null
        }
        $report | Set-Content -LiteralPath $outPath -Encoding utf8
        Write-Host "Report written to $outPath"
    }
} finally {
    # The temp compile database must not survive a throw: every path out of the analysis above,
    # including a clang-tidy failure or a write error, lands here.
    if ($tidyDatabaseTemp -and (Test-Path -LiteralPath $tidyDatabaseTemp)) {
        Remove-Item -LiteralPath $tidyDatabaseTemp -Recurse -Force -ErrorAction SilentlyContinue
    }
}

if ($failed) {
    Write-Host "clang-tidy could not analyse one or more sources (see above)." -ForegroundColor Yellow
    exit 1
}
Write-Host "clang-tidy ran on every source. Findings above are advisory." -ForegroundColor Green
exit 0
