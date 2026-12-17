param(
    [Parameter(Mandatory = $true)]
    [string]$Version,
    [string]$BuildDir = "build-review2",
    [string]$Configuration = "Release",
    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$FirefoxPath,
    [string]$Repo = "Pilot-Chaos/Spout-Put",
    [string]$FfmpegBundleRoot = "",
    [switch]$SkipVirusTotal = $false,
    [Parameter(Mandatory = $true)]
    [string]$RoomAlphaPluginRepo,
    [Parameter(Mandatory = $true)]
    [string]$RoomAlphaSpoutSenderPath
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot 'release-source-snapshot.ps1')

function Write-Step([string]$Name) {
    Write-Host ""
    Write-Host "=== $Name ==="
}

function Clear-ProxyEnv {
    foreach ($name in @("HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "http_proxy", "https_proxy", "all_proxy")) {
        Remove-Item -Path ("Env:{0}" -f $name) -ErrorAction SilentlyContinue
    }
}

function Invoke-GhApiJson([string]$Endpoint, [string]$Purpose) {
    # Windows PowerShell 5.1 turns a native command's stderr into a terminating error when it is
    # redirected with 2>&1 under ErrorActionPreference=Stop. Relax the preference for this probe and
    # decide from the exit code; the output is still kept for the error message.
    $previousErrorAction = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $output = & gh api $Endpoint 2>&1
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorAction
    }
    if ($exitCode -ne 0) {
        throw "$Purpose failed (exit=$exitCode): $($output | Out-String)"
    }
    $text = ($output | Out-String).Trim()
    if ([string]::IsNullOrWhiteSpace($text)) {
        throw "$Purpose returned no data."
    }
    try {
        return ($text | ConvertFrom-Json)
    } catch {
        throw "$Purpose returned invalid JSON: $($_.Exception.Message)"
    }
}

function Assert-GhReleaseTagMatchesCommit([string]$Repo, [string]$Tag, [string]$ExpectedCommit) {
    # The remote tag is the published target: resolve it from the GitHub API and dereference an
    # annotated tag, failing closed when it cannot be resolved or names a different commit.
    $tagRef = Invoke-GhApiJson -Endpoint "repos/$Repo/git/ref/tags/$Tag" -Purpose "Resolving remote tag $Tag"
    $objectType = [string]$tagRef.object.type
    $objectSha = [string]$tagRef.object.sha
    if ($objectType -eq "tag") {
        $tagObject = Invoke-GhApiJson -Endpoint "repos/$Repo/git/tags/$objectSha" -Purpose "Dereferencing remote annotated tag $Tag"
        $objectType = [string]$tagObject.object.type
        $objectSha = [string]$tagObject.object.sha
    }
    if ($objectType -cne "commit" -or $objectSha -notmatch '^[0-9a-fA-F]{40,64}$') {
        throw "Remote tag $Tag does not resolve to a commit object (type=$objectType, sha=$objectSha); refusing to overwrite its assets."
    }
    $remoteCommit = $objectSha.ToLowerInvariant()
    if ($remoteCommit -ne $ExpectedCommit.ToLowerInvariant()) {
        throw "Release tag $Tag already points at $remoteCommit, not the built commit $ExpectedCommit; refusing to overwrite its assets."
    }
    return $remoteCommit
}

if ([string]::IsNullOrWhiteSpace($RoomAlphaPluginRepo)) {
    throw "RoomAlphaPluginRepo is required."
}
if ([string]::IsNullOrWhiteSpace($RoomAlphaSpoutSenderPath)) {
    throw "RoomAlphaSpoutSenderPath is required."
}
# Resolve caller-relative paths against PowerShell's current location before Set-Location changes it;
# [System.IO.Path]::GetFullPath would instead resolve against the .NET process current directory.
$RoomAlphaPluginRepo = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($RoomAlphaPluginRepo)
$RoomAlphaSpoutSenderPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($RoomAlphaSpoutSenderPath)

$repoRoot = Resolve-Path (Join-Path $PSScriptRoot "..\..")
Set-Location $repoRoot

Clear-ProxyEnv

if (-not (Test-Path -LiteralPath $RoomAlphaPluginRepo -PathType Container)) {
    throw "ninja-plugin repository was not found: $RoomAlphaPluginRepo"
}
if (-not (Test-Path -LiteralPath $RoomAlphaSpoutSenderPath -PathType Leaf)) {
    throw "Spout sender fixture was not found: $RoomAlphaSpoutSenderPath"
}

$nativeQtRoot = Join-Path $repoRoot "native-qt"
# The release snapshot covers native-qt and the OBS scene-setup script packaged with it, so refuse
# a dirty snapshot scope: a modified or untracked file there would be built and hashed without
# being committed. Files outside that scope (docs, ignored local tooling) do not block the release.
$dirtyNativeQt = @(& git -C $nativeQtRoot status --porcelain=v1 --untracked-files=all -- . ../receiver/obs/setup-receiver-spout.lua 2>$null)
if ($LASTEXITCODE -ne 0) {
    throw "Could not determine whether the native-qt source tree is clean."
}
if ($dirtyNativeQt.Count -gt 0) {
    throw "Release source tree has uncommitted changes or untracked files in the release scope (native-qt and receiver/obs/setup-receiver-spout.lua); commit or move them before releasing: $($dirtyNativeQt -join '; ')"
}
Set-Location $nativeQtRoot
$preBuildSourceSnapshot = Get-ReleaseSourceSnapshot -SourceRoot $nativeQtRoot
if ($null -eq $preBuildSourceSnapshot -or
    $preBuildSourceSnapshot.sha256 -notmatch '^[0-9a-f]{64}$' -or
    [int64]$preBuildSourceSnapshot.fileCount -lt 1 -or
    [string]::IsNullOrWhiteSpace([string]$preBuildSourceSnapshot.algorithm)) {
    throw "Could not establish a complete source snapshot before the release build."
}

Write-Step "Fresh Release Build"
& cmake --build $BuildDir --config $Configuration
$compileExit = $LASTEXITCODE
if ($compileExit -ne 0) {
    throw "Fresh release build failed with exit code $compileExit."
}
$prePackageSourceSnapshot = Get-ReleaseSourceSnapshot -SourceRoot $nativeQtRoot
if ($prePackageSourceSnapshot.sha256 -cne $preBuildSourceSnapshot.sha256 -or
    $prePackageSourceSnapshot.fileCount -ne $preBuildSourceSnapshot.fileCount -or
    $prePackageSourceSnapshot.algorithm -cne $preBuildSourceSnapshot.algorithm) {
    throw "Release source snapshot changed during the build."
}

Write-Step "Build Release Artifacts"
$buildArgs = @(
    "-NoProfile",
    "-ExecutionPolicy", "Bypass",
    "-File", (Join-Path $PSScriptRoot "build-release.ps1"),
    "-BuildDir", $BuildDir,
    "-Configuration", $Configuration,
    "-Version", $Version,
    "-ExpectedSourceSnapshotSha256", $preBuildSourceSnapshot.sha256,
    "-ExpectedSourceSnapshotFileCount", $preBuildSourceSnapshot.fileCount,
    "-ExpectedSourceSnapshotAlgorithm", $preBuildSourceSnapshot.algorithm,
    "-SkipVirusTotal",
    "-RequireSigning",
    "-RequireReleaseArtifacts"
    if ($FfmpegBundleRoot) {
        "-FfmpegBundleRoot"
        $FfmpegBundleRoot
    }
)
& powershell.exe @buildArgs
$packageExit = $LASTEXITCODE
if ($packageExit -ne 0) {
    throw "build-release.ps1 failed with exit code $packageExit."
}

$distRoot = Join-Path $repoRoot "native-qt\dist"
$packagedPublisher = Join-Path $distRoot "spout-put-$Version-win64/spout-put.exe"
$artifactManifestPath = [System.IO.Path]::Combine([System.IO.Path]::GetDirectoryName([System.IO.Path]::GetFullPath($packagedPublisher)), 'release-artifact-manifest.json')
if (-not (Test-Path -LiteralPath $artifactManifestPath -PathType Leaf)) {
    throw "Packaged release artifact manifest is missing: $artifactManifestPath"
}
$artifactManifestSha256 = (Microsoft.PowerShell.Utility\Get-FileHash -LiteralPath $artifactManifestPath -Algorithm SHA256 -ErrorAction Stop).Hash.ToLowerInvariant()
if ($artifactManifestSha256 -notmatch '^[0-9a-f]{64}$') {
    throw "Packaged release artifact manifest SHA-256 is invalid."
}
$versionedSetup = Join-Path $distRoot "spout-put-$Version-setup.exe"
$versionedPortable = Join-Path $distRoot "spout-put-$Version-portable.exe"
$versionedZip = Join-Path $distRoot "spout-put-$Version-win64.zip"
$versionedFfmpegSourceInfo = Join-Path $distRoot "spout-put-$Version-ffmpeg-source-info.zip"
$stableSetup = Join-Path $distRoot "spout-put-setup.exe"
$stablePortable = Join-Path $distRoot "spout-put-portable.exe"
$stableZip = Join-Path $distRoot "spout-put-win64.zip"
$stableFfmpegSourceInfo = Join-Path $distRoot "spout-put-ffmpeg-source-info.zip"

$required = @(
    $versionedSetup,
    $versionedPortable,
    $versionedZip,
    $versionedFfmpegSourceInfo,
    $stableSetup,
    $stablePortable,
    $stableZip,
    $stableFfmpegSourceInfo
)
foreach ($path in $required) {
    if (-not (Test-Path $path)) {
        throw "Missing release artifact: $path"
    }
}

$packagedReceiver = Join-Path (Split-Path -Parent $packagedPublisher) "spout-put-receiver.exe"
foreach ($path in @(
    $packagedPublisher,
    $packagedReceiver,
    (Join-Path (Split-Path -Parent $packagedPublisher) "platforms\qwindows.dll")
)) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "Packaged publisher is incomplete: $path"
    }
}

Write-Step "Verify Code Signatures"
foreach ($path in @($packagedPublisher, $packagedReceiver, $versionedSetup, $versionedPortable)) {
    $signature = Microsoft.PowerShell.Security\Get-AuthenticodeSignature -LiteralPath $path
    if ([string]$signature.Status -ne "Valid") {
        throw "Release artifact is not validly signed: $path (status=$($signature.Status), message=$($signature.StatusMessage))"
    }
    if ($null -eq $signature.TimeStamperCertificate) {
        throw "Release artifact signature is missing an RFC3161 timestamp: $path"
    }
    $subject = if ($signature.SignerCertificate) { $signature.SignerCertificate.Subject } else { "(none)" }
    Write-Host "  SIGNED $([System.IO.Path]::GetFileName($path)) signer=$subject"
}

Write-Step "Validate Exact Packaged Artifacts"
$readinessArgs = @(
    "-NoProfile",
    "-ExecutionPolicy", "Bypass",
    "-File", (Join-Path $PSScriptRoot "run-release-readiness.ps1"),
    "-BuildDir", $BuildDir,
    "-Configuration", $Configuration,
    "-PublisherPath", $packagedPublisher,
    "-ArtifactManifestPath", $artifactManifestPath,
    "-ArtifactManifestSha256", $artifactManifestSha256,
    "-FirefoxPath", $FirefoxPath,
    "-RoomAlphaPublisherPath", $packagedPublisher,
    "-RoomAlphaPluginRepo", $RoomAlphaPluginRepo,
    "-RoomAlphaSpoutSenderPath", $RoomAlphaSpoutSenderPath
)
& powershell.exe @readinessArgs
$readinessExit = $LASTEXITCODE
if ($readinessExit -ne 0) {
    throw "Post-package release readiness failed with exit code $readinessExit."
}

$aliasIdentityArgs = @(
    '-NoProfile',
    '-ExecutionPolicy', 'Bypass',
    '-File', (Join-Path $PSScriptRoot '../e2e/release-artifact-alias-identity-regression.ps1'),
    '-DistDir', $distRoot,
    '-Version', $Version
)
& powershell.exe @aliasIdentityArgs
$aliasIdentityExit = $LASTEXITCODE
if ($aliasIdentityExit -ne 0) { throw 'Release artifact alias identity validation failed.' }

if (-not $SkipVirusTotal) {
    $virusTotalArgs = @(
        "-NoProfile",
        "-ExecutionPolicy", "Bypass",
        "-File", (Join-Path $PSScriptRoot "submit-virustotal.ps1"),
        "-DistDir", $distRoot,
        "-Version", $Version
    )
    & powershell.exe @virusTotalArgs
    $virusTotalExit = $LASTEXITCODE
    if ($virusTotalExit -ne 0) {
        Write-Warning "VirusTotal submission failed with exit code $virusTotalExit; the validated release will continue."
    }
}

$tag = "v$Version"
$title = "Spout Put v$Version"
$notesPath = Join-Path $repoRoot ("release-notes-{0}.md" -f $tag)
$notes = @"
## Spout Put $Version

Automated release from native QA flow:
- Fresh failure-blocking release build
- Build/package
- Exact packaged-artifact release readiness
- FFmpeg source/build info archive
- Code signing (required; signatures verified before publishing)
- VirusTotal submission (best effort)
"@
$gitCommit = (git -C $repoRoot rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($gitCommit)) {
    throw "Could not resolve HEAD commit for GitHub release target."
}
Set-Content -Path $notesPath -Value $notes -Encoding UTF8
try {
    Write-Step "Create/Update GitHub Release"
    $releaseExists = $false
    # Windows PowerShell 5.1 turns a native command's stderr into a terminating error when it is
    # redirected with 2>&1 under ErrorActionPreference=Stop. `gh release view` reports a missing tag
    # on stderr with exit 1, so relax the preference for exactly this probe and decide from the
    # exit code; the message is still kept for an unexpected failure.
    $viewOutput = @()
    $viewExit = 1
    $previousErrorAction = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $viewOutput = & gh release view $tag --repo $Repo --json tagName 2>&1
        $viewExit = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorAction
    }
    if ($viewExit -eq 0) {
        $releaseExists = $true
    } elseif (($viewOutput | Out-String) -notmatch 'release not found|HTTP 404') {
        throw "gh release view failed unexpectedly (exit=$viewExit): $($viewOutput | Out-String)"
    }

    if ($releaseExists) {
        # `gh release create` creates the tag remotely, so a local tag lookup is not proof of the
        # published target and fails open when the tag is absent locally. Re-uploading replaces a
        # published tag's assets with --clobber: verify the remote tag names this built commit.
        [void](Assert-GhReleaseTagMatchesCommit -Repo $Repo -Tag $tag -ExpectedCommit $gitCommit)
        $uploadAssets = @(
            $versionedSetup,
            $versionedPortable,
            $versionedZip,
            $versionedFfmpegSourceInfo,
            $stableSetup,
            $stablePortable,
            $stableZip,
            $stableFfmpegSourceInfo
        )
        gh release upload $tag @uploadAssets --clobber --repo $Repo
        $uploadExit = $LASTEXITCODE
        if ($uploadExit -ne 0) {
            throw "gh release upload failed with exit code $uploadExit."
        }
        gh release edit $tag --repo $Repo --title $title --notes-file $notesPath --latest
        $editExit = $LASTEXITCODE
        if ($editExit -ne 0) {
            throw "gh release edit failed with exit code $editExit."
        }
    } else {
        $uploadAssets = @(
            $versionedSetup,
            $versionedPortable,
            $versionedZip,
            $versionedFfmpegSourceInfo,
            $stableSetup,
            $stablePortable,
            $stableZip,
            $stableFfmpegSourceInfo
        )
        gh release create $tag @uploadAssets --repo $Repo --target $gitCommit --title $title --notes-file $notesPath --latest
        $createExit = $LASTEXITCODE
        if ($createExit -ne 0) {
            throw "gh release create failed with exit code $createExit."
        }
    }
} finally {
    Remove-Item -Path $notesPath -Force -ErrorAction SilentlyContinue
}

Write-Host ""
Write-Host "Release completed: https://github.com/$Repo/releases/tag/$tag"
