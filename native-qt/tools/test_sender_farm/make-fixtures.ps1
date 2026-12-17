# Generates the pre-encoded sender-farm fixtures.
# Design: .research/0.3-receiver/test-sender-farm-preencoded-design.md
#
# Media never enters the repository. Files land under /untracked/test-sender-farm/fixtures/, which the root
# .gitignore already covers ("Move anything that must never be committed under /untracked/"). What IS
# committed is this script, fixtures/manifest.json and fixtures/expected.sha256, so a checkout reproduces
# the media instead of shipping it.
#
# Determinism is the whole point: every setting that could vary is pinned, wall-clock metadata is
# suppressed, and -Verify compares every file against expected.sha256. A fixture that changes silently would
# invalidate every measurement taken after it, so a mismatch is a hard error.
#
# The fixtures mirror what Spout Put itself sends (read from native-qt/include/versus/media_defaults.h and
# native-qt/src/video/video_encoder.cpp): 1920x1080 at 60 fps, 12000 kbps CBR, NVENC preset p4 with the
# low-latency tune, keyframes every 2.5 s, -forced-idr for H.264/H.265. A fixture whose rate control differs
# from the product would measure a stream the product never sends.

[CmdletBinding()]
param(
    # Write any missing media files.
    [switch]$Generate,
    # Generate anything missing, then compare every file against expected.sha256.
    [switch]$Verify,
    # Delete and regenerate every file.
    [switch]$Force,
    # Prove the script's preconditions and one end-to-end round trip, without touching the real media.
    [switch]$SelfTest,
    # Rewrite expected.sha256 from what is on disk. Only for a deliberate re-pin (new FFmpeg build).
    [switch]$Record,
    # Where media goes. Defaults to the repo's untracked area, which is gitignored by design.
    [string]$MediaRoot
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$scriptDir = Split-Path -Parent $PSCommandPath
$repoRoot = (Resolve-Path (Join-Path $scriptDir '../../..')).Path
$fixturesDir = Join-Path $scriptDir 'fixtures'
$manifestPath = Join-Path $fixturesDir 'manifest.json'
$expectedPath = Join-Path $fixturesDir 'expected.sha256'
if (-not $MediaRoot) {
    $MediaRoot = Join-Path $repoRoot 'untracked/test-sender-farm/fixtures'
}

# The staged FFmpeg that ships next to the built binaries: no downloads, no PATH lookups, and the same
# binary the product tests use.
function Resolve-Ffmpeg {
    $candidates = @(
        (Join-Path $repoRoot 'native-qt/build/bin/ffmpeg/bin/ffmpeg.exe'),
        (Join-Path $repoRoot 'native-qt/build-ci/bin/ffmpeg/bin/ffmpeg.exe'),
        (Join-Path $repoRoot 'untracked/ffmpeg/bin/ffmpeg.exe')
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return $candidate
        }
    }
    throw "staged ffmpeg not found. Build native-qt once (its test environment stages build/bin/ffmpeg) or place one at untracked/ffmpeg/bin/ffmpeg.exe."
}

$ffmpeg = Resolve-Ffmpeg

# Windows PowerShell 5.1 turns a native command's stderr into ErrorRecords when redirected with 2>&1, and
# with ErrorActionPreference=Stop that throws on ffmpeg's banner before the exit code is readable. Every
# ffmpeg call therefore relaxes the preference for exactly that invocation and restores it afterwards.
function Invoke-Encoder {
    param([string[]]$Arguments)
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = & $ffmpeg @Arguments 2>&1
        $code = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $previous
    }
    if ($code -ne 0) {
        throw ("ffmpeg failed (exit {0}): {1}`n  arguments: {2}" -f $code,
            (($output | Select-Object -Last 4) -join ' | '), ($Arguments -join ' '))
    }
}

# Read-only ffmpeg calls (listing encoders, inspecting a stream) write to stderr and may exit non-zero by
# design, so they get their own wrapper instead of the failure-checked Invoke-Encoder.
function Invoke-FfmpegText {
    param([string[]]$Arguments)
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = & $ffmpeg @Arguments 2>&1
        $code = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $previous
    }
    return [pscustomobject]@{ Output = @($output | ForEach-Object { "$_" }); Code = $code }
}

# A fixture build is minutes of ffmpeg on the same CPU/GPU a build needs, so it takes the same mutex
# native-qt/qa/lock-run.ps1 uses for builds and tests. Since 1274742 that script maps every non-lint name
# (build, ctest, ffmpeg) to "buildtest" so a relink cannot overlap a running test or fixture encode.
# It does not protect against a kill by image name: that is a coordination rule, not something a lock can
# prevent, and it is restated in the plan.
function Enter-FfmpegLock {
    $mutex = New-Object System.Threading.Mutex($false, 'Global\SpoutPutReceiver-buildtest')
    try {
        $acquired = $mutex.WaitOne([TimeSpan]::FromMinutes(45))
    }
    catch [System.Threading.AbandonedMutexException] {
        # The previous owner died while holding it; WaitOne has granted the lock to us.
        Write-Warning 'Previous buildtest lock owner abandoned the mutex; continuing'
        $acquired = $true
    }
    if (-not $acquired) {
        $mutex.Dispose()
        throw 'timed out after 45 minutes waiting for Global\SpoutPutReceiver-buildtest'
    }
    return $mutex
}

function Exit-FfmpegLock {
    param($Mutex)
    if ($null -eq $Mutex) { return }
    try { $Mutex.ReleaseMutex() } catch { }
    finally { $Mutex.Dispose() }
}

# SHA-256 through .NET rather than Get-FileHash: the Windows PowerShell 5.1 that runs this script here has an
# empty $PSModulePath, so module cmdlets are not discoverable (measured: Get-FileHash -> CommandNotFound).
function Get-Sha256Hex {
    param([string]$Path)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $stream = [System.IO.File]::OpenRead($Path)
        try {
            $hash = $sha.ComputeHash($stream)
        }
        finally {
            $stream.Dispose()
        }
    }
    finally {
        $sha.Dispose()
    }
    return ([System.BitConverter]::ToString($hash)).Replace('-', '').ToLowerInvariant()
}

# temp-then-move, so an interrupted run cannot leave a half file that later passes a size check.
function Write-Atomically {
    param([string]$Path, [scriptblock]$Write)
    $temporary = "$Path.partial"
    if (Test-Path -LiteralPath $temporary) {
        Remove-Item -LiteralPath $temporary -Force
    }
    & $Write $temporary
    if (-not (Test-Path -LiteralPath $temporary)) {
        throw "the encoder produced no file at $temporary"
    }
    $length = (Get-Item -LiteralPath $temporary).Length
    if ($length -lt 1024) {
        throw "the encoder produced only $length bytes at $temporary"
    }
    Move-Item -LiteralPath $temporary -Destination $Path -Force
}

# --- sources -------------------------------------------------------------------------------------------

function Get-VideoSource {
    param([int]$Width, [int]$Height, [int]$Seconds)
    return @('-f', 'lavfi', '-i', "testsrc2=size=${Width}x${Height}:rate=60:duration=$Seconds")
}

function Get-SbsSource {
    # Packed SBS: the source is built at the *packed* size, left half colour, right half the alpha half.
    param([int]$Width, [int]$Height, [int]$Seconds)
    $half = [int]($Width / 2)
    # The right half is tinted, not painted over. An opaque fill erases testsrc2's motion and the encoder
    # then has almost nothing to code: measured 23 KB for 10 s of 3840x1080 AV1, a fixture that would make
    # every bitrate and fps measurement meaningless. A 55% white blend keeps the motion, and the grid adds
    # the high-frequency detail a real alpha ramp presents to a codec.
    $filter = "drawbox=x=${half}:y=0:w=${half}:h=${Height}:c=white@0.55:t=fill," +
              "drawgrid=x=${half}:y=0:w=${half}:h=${Height}:w=16:h=16:t=1:c=black@0.8"
    # ${Width} braces matter: "$Width`:`rate=..." would swallow the x-height half of the geometry.
    return @('-f', 'lavfi', '-i', "testsrc2=size=${Width}x${Height}:rate=60:duration=$Seconds",
        '-vf', $filter)
}

function Get-AudioSweepSource {
    param([int]$Seconds)
    # 200 Hz -> 2 kHz inside the sample stream itself, so the receiver can assert a rising zero-crossing rate.
    return @('-f', 'lavfi', '-i', "aevalsrc=sin(2*PI*(200*t+90*t*t)):s=48000:d=$Seconds")
}

function Get-ToneSource {
    param([int]$Seconds, [int]$Frequency)
    # ${Frequency} braces: "$Frequency`:`sample_rate..." would be parsed as a variable with a colon suffix.
    return @('-f', 'lavfi', '-i', "sine=frequency=${Frequency}:sample_rate=48000:duration=$Seconds")
}

function Get-SilenceSource {
    param([int]$Seconds)
    return @('-f', 'lavfi', '-i', "anullsrc=r=48000:cl=stereo:d=$Seconds")
}

# --- the product's send settings -----------------------------------------------------------------------

# The send side's own settings, read from source rather than guessed, because they are proven for every
# codec the product ships:
#   media_defaults.h        : 1920x1080, 60 fps, 12000 kbps
#   EncoderConfig           : bitrate 12000, maxBitrate 12000, gopSize = VideoFps (60), bFrames 0,
#                             lowLatency true
#   buildExternalFfmpegArgs : -b:v <bitrate>k -maxrate <max(bitrate+4000, 1.5*bitrate)>k
#                             -bufsize <2 * maxrate>k, -g <gop>, -force_key_frames expr:gte(t,n_forced*2.5),
#                             and on NVENC: -preset p4 -tune ll -zerolatency 1 -delay 0 -rc cbr
#                             -strict_gop 1 -rc-lookahead 0 -bf 0 -spatial-aq 1, plus
#                             -forced-idr 1 -aud 1 for H.264/H.265 and -pix_fmt nv12 for AV1.
# The fixtures reproduce that argument vector, so a fixture is a stream the product really emits.
$productBitrateKbps = 12000
$productGopFrames = 60                          # gopSize = defaults::VideoFps
$productKeyFrameExpr = 'expr:gte(t,n_forced*2.5)'  # product forces an IDR every 2.5 s regardless of gop

# detail::externalFfmpegMaxRateKbps / externalFfmpegBufferSizeKbps, reproduced exactly.
function Get-ProductMaxRateKbps {
    param([int]$BitrateKbps)
    return [Math]::Max($BitrateKbps + 4000, [int](($BitrateKbps * 3) / 2))
}

function Get-ProductRateControl {
    param([int]$BitrateKbps)
    $max = Get-ProductMaxRateKbps -BitrateKbps $BitrateKbps
    return @('-b:v', "$($BitrateKbps)k", '-maxrate', "$($max)k", '-bufsize', "$($max * 2)k",
        '-rc', 'cbr', '-strict_gop', '1', '-rc-lookahead', '0', '-spatial-aq', '1')
}

function New-VideoFixture {
    param(
        [string]$Path, [string]$Codec, [int]$Width, [int]$Height, [int]$Seconds,
        [bool]$PackedSbs, [int]$BitrateKbps = $productBitrateKbps
    )
    $source = if ($PackedSbs) { Get-SbsSource -Width $Width -Height $Height -Seconds $Seconds }
              else { Get-VideoSource -Width $Width -Height $Height -Seconds $Seconds }
    $rateControl = Get-ProductRateControl -BitrateKbps $BitrateKbps
    $pacing = @('-preset', 'p4', '-tune', 'll', '-zerolatency', '1', '-delay', '0') + $rateControl +
        @('-bf', '0', '-g', "$productGopFrames", '-force_key_frames', $productKeyFrameExpr,
        '-fflags', '+bitexact')

    switch ($Codec) {
        'h264' {
            # -aud 1 is the product's own flag (video_encoder.cpp), not a bitstream filter bolted on here.
            $tail = @('-c:v', 'h264_nvenc') + $pacing + @('-forced-idr', '1', '-aud', '1',
                '-pix_fmt', 'yuv420p', '-f', 'h264')
        }
        'hevc' {
            $tail = @('-c:v', 'hevc_nvenc') + $pacing + @('-forced-idr', '1', '-aud', '1',
                '-pix_fmt', 'yuv420p', '-f', 'hevc')
        }
        'av1' {
            # AV1 takes no -forced-idr/-aud and the hardware encoder ingests nv12 directly (the product
            # avoids an nv12->yuv420p swscale per frame for exactly this reason). Measured on this host:
            # av1_nvenc IGNORES -rc constqp -qp (qp 36 and qp 46 both gave ~50 Mbit/s), while this pinned
            # CBR vector reproduces the same bytes twice.
            $tail = @('-c:v', 'av1_nvenc') + $pacing + @('-pix_fmt', 'nv12', '-f', 'ivf')
        }
        default { throw "unknown codec '$Codec'" }
    }

    Write-Atomically -Path $Path -Write {
        param($out)
        Invoke-Encoder -Arguments (@('-hide_banner', '-loglevel', 'error', '-nostats') + $source + $tail + @('-y', $out))
    }
}

function New-AudioFixture {
    param([string]$Path, [string]$Kind, [int]$Seconds)
    $source = switch ($Kind) {
        'sweep' { Get-AudioSweepSource -Seconds $Seconds }
        'tone440' { Get-ToneSource -Seconds $Seconds -Frequency 440 }
        'tone1000' { Get-ToneSource -Seconds $Seconds -Frequency 1000 }
        'silence' { Get-SilenceSource -Seconds $Seconds }
        default { throw "unknown audio fixture '$Kind'" }
    }
    # -f opus IS the Ogg Opus muxer in FFmpeg (verified: "Muxer opus [Ogg Opus]"), so a bare raw-Opus file
    # cannot be produced by it. The Ogg path is what the farm's OggOpusReader consumes.
    Write-Atomically -Path $Path -Write {
        param($out)
        Invoke-Encoder -Arguments (@('-hide_banner', '-loglevel', 'error', '-nostats') + $source + @('-fflags', '+bitexact', '-c:a', 'libopus',
                '-b:a', '64k', '-ar', '48000', '-f', 'opus', '-y', $out))
    }
}

# --- the fixture set ------------------------------------------------------------------------------------

function Get-FixtureDefinitions {
    return @(
        @{ Name = 'h264-sbs-3840x1080p60.h264'; Kind = 'video'; Codec = 'h264'; Width = 3840; Height = 1080; Sbs = $true }
        @{ Name = 'h264-opaque-1920x1080p60.h264'; Kind = 'video'; Codec = 'h264'; Width = 1920; Height = 1080; Sbs = $false }
        @{ Name = 'hevc-sbs-3840x1080p60.hevc'; Kind = 'video'; Codec = 'hevc'; Width = 3840; Height = 1080; Sbs = $true }
        @{ Name = 'hevc-opaque-1920x1080p60.hevc'; Kind = 'video'; Codec = 'hevc'; Width = 1920; Height = 1080; Sbs = $false }
        @{ Name = 'av1-sbs-3840x1080p60.ivf'; Kind = 'video'; Codec = 'av1'; Width = 3840; Height = 1080; Sbs = $true }
        @{ Name = 'av1-opaque-1920x1080p60.ivf'; Kind = 'video'; Codec = 'av1'; Width = 1920; Height = 1080; Sbs = $false }
        # The rejection slot: a real 2560x1440 file whose *manifest announcement* claims display 2560 with
        # packing on, i.e. a 5120x1440 packed frame no H.264 encoder can produce.
        @{ Name = 'h264-sbs-2560x1440p60.h264'; Kind = 'video'; Codec = 'h264'; Width = 2560; Height = 1440; Sbs = $true }
        # Positive companion: a 5120-wide packed frame that IS legal for its codec (limit 8192), so a run
        # cannot pass the rejection test by refusing everything large.
        @{ Name = 'av1-sbs-5120x1080p60.ivf'; Kind = 'video'; Codec = 'av1'; Width = 5120; Height = 1080; Sbs = $true }
        # Edge case the send side can be dialled to: packed SBS AV1 pinned at 4500 kbps CBR. A starved but
        # legal stream is where a decoder or the unpacker is most likely to misbehave.
        @{ Name = 'av1-sbs-3840x1080p60-cbr4500k.ivf'; Kind = 'video'; Codec = 'av1'; Width = 3840; Height = 1080; Sbs = $true; BitrateKbps = 4500 }
        @{ Name = 'sweep-200-2000.ogg'; Kind = 'audio'; AudioKind = 'sweep' }
        @{ Name = 'tone-440.ogg'; Kind = 'audio'; AudioKind = 'tone440' }
        @{ Name = 'silence.ogg'; Kind = 'audio'; AudioKind = 'silence' }
    )
}

# --- manifest and hashes ------------------------------------------------------------------------------

function Read-Manifest {
    if (-not (Test-Path -LiteralPath $manifestPath)) {
        throw "manifest not found: $manifestPath"
    }
    return Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
}

function Assert-FixturePreconditions {
    $manifest = Read-Manifest
    if ($manifest.version -ne 1) { throw "unsupported manifest version $($manifest.version)" }
    $declared = @($manifest.fixtures | ForEach-Object { $_.file })
    $defined = @(Get-FixtureDefinitions | ForEach-Object { $_.Name })
    foreach ($name in $defined) {
        if ($declared -notcontains $name) { throw "fixture '$name' is generated but missing from manifest.json" }
    }
    foreach ($name in $declared) {
        if ($defined -notcontains $name) { throw "manifest lists '$name' but the script does not generate it" }
    }
    $duplicates = @($declared | Group-Object | Where-Object { $_.Count -gt 1 })
    if ($duplicates.Count -gt 0) { throw "duplicate fixture names in manifest: $($duplicates.Name -join ', ')" }
    return $manifest
}

function Get-ExpectedHashes {
    $map = @{}
    if (-not (Test-Path -LiteralPath $expectedPath)) { return $map }
    foreach ($line in Get-Content -LiteralPath $expectedPath) {
        if (-not $line -or $line.StartsWith('#')) { continue }
        $parts = $line -split '\s+', 2
        if ($parts.Count -ne 2) { throw "malformed expected.sha256 line: $line" }
        $map[$parts[1]] = $parts[0]
    }
    return $map
}

function Save-ExpectedHashes {
    param([string]$Root)
    $lines = @('# Generated by make-fixtures.ps1 -Record. One line per media file: <sha256>  <file name>.',
        '# Re-pin deliberately after an FFmpeg change; never hand-edit.',
        "# ffmpeg: $((Invoke-FfmpegText -Arguments @('-hide_banner', '-version')).Output[0])")
    foreach ($definition in (Get-FixtureDefinitions)) {
        $path = Join-Path $Root $definition.Name
        if (-not (Test-Path -LiteralPath $path)) { throw "cannot record a hash for a missing file: $path" }
        $hash = Get-Sha256Hex -Path $path
        $lines += ("{0}  {1}" -f $hash, $definition.Name)
    }
    Set-Content -LiteralPath $expectedPath -Value $lines -Encoding utf8
}

# --- commands -------------------------------------------------------------------------------------------

function Invoke-Generate {
    param([bool]$RegenerateAll)
    if (-not (Test-Path -LiteralPath $MediaRoot)) {
        New-Item -ItemType Directory -Path $MediaRoot -Force | Out-Null
    }
    $seconds = 10
    $lock = Enter-FfmpegLock
    try {
    foreach ($definition in (Get-FixtureDefinitions)) {
        $path = Join-Path $MediaRoot $definition.Name
        if ((Test-Path -LiteralPath $path) -and -not $RegenerateAll) {
            Write-Host "keep   $($definition.Name)"
            continue
        }
        Write-Host "build  $($definition.Name)"
        if ($definition.Kind -eq 'video') {
            $bitrate = if ($definition.ContainsKey('BitrateKbps')) { $definition.BitrateKbps }
                       else { $productBitrateKbps }
            New-VideoFixture -Path $path -Codec $definition.Codec -Width $definition.Width `
                -Height $definition.Height -Seconds $seconds -PackedSbs $definition.Sbs `
                -BitrateKbps $bitrate
        }
        else {
            New-AudioFixture -Path $path -Kind $definition.AudioKind -Seconds $seconds
        }
    }
    }
    finally {
        Exit-FfmpegLock -Mutex $lock
    }
}

function Invoke-Verify {
    param([bool]$RegenerateMissing)
    $manifest = Assert-FixturePreconditions
    $expected = Get-ExpectedHashes
    if ($expected.Count -eq 0) { throw "expected.sha256 is empty; generate the fixtures and -Record first" }

    $missing = @()
    foreach ($name in @($manifest.fixtures | ForEach-Object { $_.file })) {
        if (-not (Test-Path -LiteralPath (Join-Path $MediaRoot $name))) { $missing += $name }
    }
    if ($missing.Count -gt 0 -and $RegenerateMissing) {
        Write-Host "generating $($missing.Count) missing file(s)"
        Invoke-Generate -RegenerateAll $false
    }

    $failure = 0
    foreach ($name in @($manifest.fixtures | ForEach-Object { $_.file })) {
        $path = Join-Path $MediaRoot $name
        if (-not (Test-Path -LiteralPath $path)) {
            Write-Host "MISSING  $name (expected $($expected[$name]))" -ForegroundColor Red
            $failure++
            continue
        }
        $actual = Get-Sha256Hex -Path $path
        if (-not $expected.ContainsKey($name)) {
            Write-Host "UNPINNED $name (actual $actual; no line in expected.sha256)" -ForegroundColor Red
            $failure++
        }
        elseif ($actual -ne $expected[$name]) {
            Write-Host "MISMATCH $name" -ForegroundColor Red
            Write-Host "  expected $($expected[$name])"
            Write-Host "  actual   $actual"
            $failure++
        }
        else {
            Write-Host "ok       $name"
        }
    }
    if ($failure -gt 0) {
        throw "$failure fixture(s) failed verification; nothing was rewritten (use -Record only for a deliberate re-pin)"
    }
    Write-Host "verify: all $($manifest.fixtures.Count) fixtures match expected.sha256"
}

# Prove the preconditions and one round trip without generating the full set: a two-frame encode at a small
# size, parsed back out of the bitstream, catches a broken ffmpeg, a missing encoder or a lost VUI in
# seconds rather than after a two-minute fixture build.
function Invoke-SelfTest {
    Write-Host "self-test: ffmpeg $ffmpeg"
    $encoders = (Invoke-FfmpegText -Arguments @('-hide_banner', '-encoders')).Output
    foreach ($needed in @('h264_nvenc', 'hevc_nvenc', 'av1_nvenc', 'libopus')) {
        if (-not ($encoders | Select-String -Pattern "\s$needed\s" -Quiet)) {
            throw "required encoder '$needed' is missing from the staged ffmpeg"
        }
    }

    $manifest = Assert-FixturePreconditions
    $expected = Get-ExpectedHashes
    if ($expected.Count -eq 0) {
        # Bootstrapping may run before the first -Record; a *partial* pin must never pass, because that is a
        # fixture whose hash nobody checked.
        Write-Warning "expected.sha256 is empty: fixtures are not pinned yet (run -Generate -Record)"
    }
    else {
        foreach ($name in @($manifest.fixtures | ForEach-Object { $_.file })) {
            if (-not $expected.ContainsKey($name)) { throw "expected.sha256 has no hash for $name" }
        }
    }

    # The probe lives inside the workspace, not in %TEMP%: measured 2026-12-04, ffmpeg gets
    # "Permission denied" (exit -13) writing anywhere under the process temp directory while the shell
    # itself can write there, so a child process is confined to the workspace. The path is gitignored.
    $probeRoot = Join-Path $repoRoot 'untracked/test-sender-farm/.selftest'
    New-Item -ItemType Directory -Path $probeRoot -Force | Out-Null
    $probe = Join-Path $probeRoot ([guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $probe -Force | Out-Null
    try {
        $rc = Get-ProductRateControl -BitrateKbps 2000
        $h264 = Join-Path $probe 'probe.h264'
        Invoke-Encoder -Arguments (@('-f', 'lavfi', '-i', 'testsrc2=size=320x192:rate=60:duration=0.1',
                '-frames:v', '2', '-fflags', '+bitexact', '-g', '150', '-pix_fmt', 'yuv420p',
                '-c:v', 'h264_nvenc', '-preset', 'p4') + $rc +
            @('-aud', '1', '-f', 'h264', '-y', $h264))
        $bytes = [System.IO.File]::ReadAllBytes($h264)
        $auds = 0
        for ($i = 0; $i + 4 -lt $bytes.Length; $i++) {
            if ($bytes[$i] -eq 0 -and $bytes[$i + 1] -eq 0 -and $bytes[$i + 2] -eq 1) {
                if ($bytes[$i + 3] -eq 9) { $auds++ }
                $i += 2
            }
        }
        if ($auds -lt 1) { throw "the H.264 probe carries no AUD; the access-unit reader would be guessing" }
        Write-Host "self-test: H.264 probe has $auds AUD(s)"

        $probeInfo = Invoke-FfmpegText -Arguments @('-hide_banner', '-i', $h264)
        $reported = ($probeInfo.Output | Select-String -Pattern 'Stream #0:0' | Select-Object -First 1).Line
        if (-not ($reported -match '(\d+) tbr')) { throw "the H.264 probe reports no tbr: $reported" }
        Write-Host ("self-test: H.264 probe reports '{0}'" -f ($reported -replace '\s+', ' ').Trim())

        $ivf = Join-Path $probe 'probe.ivf'
        Invoke-Encoder -Arguments (@('-f', 'lavfi', '-i', 'testsrc2=size=320x192:rate=60:duration=0.1',
                '-frames:v', '2', '-fflags', '+bitexact', '-g', '150', '-pix_fmt', 'nv12',
                '-c:v', 'av1_nvenc', '-preset', 'p4') + $rc + @('-f', 'ivf', '-y', $ivf))
        $ivfBytes = [System.IO.File]::ReadAllBytes($ivf)
        $fourcc = [System.Text.Encoding]::ASCII.GetString($ivfBytes, 8, 4)
        $width = [System.BitConverter]::ToUInt16($ivfBytes, 12)
        if ($fourcc -ne 'AV01' -or $width -ne 320) {
            throw "the IVF probe header is wrong: fourcc=$fourcc width=$width"
        }
        Write-Host "self-test: IVF probe header AV01 ${width}x$([System.BitConverter]::ToUInt16($ivfBytes, 14))"

        $ogg = Join-Path $probe 'probe.ogg'
        Invoke-Encoder -Arguments (@('-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=0.1',
                '-fflags', '+bitexact', '-c:a', 'libopus', '-b:a', '64k', '-f', 'opus', '-y', $ogg))
        $oggBytes = [System.IO.File]::ReadAllBytes($ogg)
        if (-not ([System.Text.Encoding]::ASCII.GetString($oggBytes, 0, 4) -eq 'OggS')) {
            throw "the Opus probe is not Ogg-framed"
        }
        Write-Host "self-test: Opus probe starts with OggS"
    }
    finally {
        Remove-Item -LiteralPath $probe -Recurse -Force -ErrorAction SilentlyContinue
    }
    Write-Host "self-test: ok ($($manifest.fixtures.Count) fixtures declared, $($expected.Count) hashes recorded)"
}

if (-not ($Generate -or $Verify -or $SelfTest -or $Force -or $Record)) {
    Write-Host "usage: make-fixtures.ps1 -SelfTest | -Generate [-Force] | -Verify | -Record"
    Write-Host "media root: $MediaRoot"
    return
}

if ($SelfTest) { Invoke-SelfTest }
if ($Force) { Invoke-Generate -RegenerateAll $true }
elseif ($Generate) { Invoke-Generate -RegenerateAll $false }
if ($Record) { Save-ExpectedHashes -Root $MediaRoot; Write-Host "recorded $expectedPath" }
if ($Verify) { Invoke-Verify -RegenerateMissing $true }
