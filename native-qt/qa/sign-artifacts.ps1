param(
    [string]$DistDir = "",
    [ValidatePattern('^\d+\.\d+\.\d+$')]
    [string]$Version = "",
    [string]$CodeSigningRepo = "C:\Users\Steve\code\code-signing",
    [string]$AzureSigningMetadata = "",
    [string]$AzureDlibPath = "",
    [string[]]$FilePaths = @(),
    [string[]]$TimestampServers = @(
        "http://timestamp.digicert.com",
        "http://timestamp.sectigo.com",
        "http://timestamp.globalsign.com/tsa/r6advanced1"
    ),
    [string]$AzureTimestampServer = "http://timestamp.acs.microsoft.com",
    [switch]$FailOnError = $false
)

$ErrorActionPreference = "Stop"

function Resolve-SigntoolPath {
    $command = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($command) {
        return $command.Source
    }

    $candidate = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -like "*\x64\signtool.exe" } |
        Sort-Object FullName -Descending |
        Select-Object -First 1
    if ($candidate) {
        return $candidate.FullName
    }

    return ""
}

function Resolve-CodeSigningPassword([string]$CodeSigningRepoPath) {
    if ($env:WIN_CSC_KEY_PASSWORD) {
        $value = $env:WIN_CSC_KEY_PASSWORD.Trim()
        if ($value) {
            return $value
        }
    }

    $configPath = Join-Path $CodeSigningRepoPath "secrets\decrypted\build-config.env"
    if (-not (Test-Path $configPath)) {
        return ""
    }

    $line = Get-Content $configPath -ErrorAction Stop | Where-Object { $_ -match '^WIN_CSC_KEY_PASSWORD=' } | Select-Object -First 1
    if (-not $line) {
        return ""
    }

    return ($line -replace '^WIN_CSC_KEY_PASSWORD=', '').Trim()
}

function Resolve-AzureDlibPath([string]$ExplicitPath) {
    $candidates = @($ExplicitPath, $env:AZURE_SIGNING_DLIB) | Where-Object { -not [string]::IsNullOrWhiteSpace($_) }
    foreach ($p in $candidates) {
        if (Test-Path -LiteralPath $p -PathType Leaf) {
            return (Resolve-Path -LiteralPath $p).Path
        }
    }

    $searchRoots = @(
        (Join-Path $env:LOCALAPPDATA "Microsoft\MicrosoftArtifactSigningClientTools"),
        (Join-Path $env:LOCALAPPDATA "Microsoft\MicrosoftTrustedSigningClientTools"),
        (Join-Path $env:ProgramFiles "Microsoft\MicrosoftArtifactSigningClientTools"),
        (Join-Path ${env:ProgramFiles(x86)} "Microsoft\MicrosoftArtifactSigningClientTools")
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Container) }

    foreach ($root in $searchRoots) {
        $candidates = @(Get-ChildItem -LiteralPath $root -Recurse -Filter "Azure.CodeSigning.Dlib.dll" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -notlike '*\x86\*' })
        $found = $candidates |
            Sort-Object @{ Expression = { $_.FullName -like '*\x64\*' }; Descending = $true }, @{ Expression = { $_.LastWriteTimeUtc }; Descending = $true } |
            Select-Object -First 1
        if ($found) {
            return $found.FullName
        }
    }

    return ""
}

function Resolve-AzCliDirectory {
    $command = Get-Command az.cmd, az -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($command) {
        return (Split-Path -Parent $command.Source)
    }

    $candidates = @(
        "C:\Program Files\Microsoft SDKs\Azure\CLI2\wbin",
        "C:\Program Files\Azure\CLI2\wbin",
        "C:\Program Files (x86)\Microsoft SDKs\Azure\CLI2\wbin",
        (Join-Path $env:LOCALAPPDATA "Programs\Azure CLI\wbin")
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath (Join-Path $candidate "az.cmd") -PathType Leaf) {
            return $candidate
        }
    }
    return ""
}

function Sign-FileAzure([string]$signtoolPath, [string]$dlibPath, [string]$metadataPath, [string]$filePath, [string]$timestampServer) {
    Write-Host "  Signing $([System.IO.Path]::GetFileName($filePath)) via Azure Artifact Signing ($timestampServer)"
    & $signtoolPath sign /v /fd SHA256 /tr $timestampServer /td SHA256 /dlib $dlibPath /dmdf $metadataPath $filePath | Out-Host
    if ($LASTEXITCODE -ne 0) {
        throw "signtool (Azure Artifact Signing) failed for '$filePath' with exit code $LASTEXITCODE"
    }
}

function Sign-File([string]$signtoolPath, [string]$pfxPath, [string]$password, [string]$filePath, [string[]]$timestampServers) {
    $attempts = if ($timestampServers -and @($timestampServers).Count -gt 0) {
        @($timestampServers)
    } else {
        @("http://timestamp.digicert.com")
    }

    $errors = @()
    foreach ($server in $attempts) {
        Write-Host "  Signing $([System.IO.Path]::GetFileName($filePath)) with timestamp server: $server"
        & $signtoolPath sign /fd SHA256 /td SHA256 /tr $server /f $pfxPath /p $password $filePath | Out-Host
        if ($LASTEXITCODE -eq 0) {
            return
        }
        $errors += "$server exited $LASTEXITCODE"
    }

    throw "signtool failed for '$filePath' with timestamp attempts: $($errors -join '; ')"
}

function Test-SignatureAcceptable($signature) {
    if (-not $signature) {
        return $false
    }
    if (-not $signature.SignerCertificate) {
        return $false
    }

    # Local trust may report UnknownError for private/self-signed cert chains.
    # Reject explicit trust/format/hash failures.
    $hardFailures = @("NotSigned", "HashMismatch", "NotSupportedFileFormat", "Incompatible", "NotTrusted")
    if ($hardFailures -contains [string]$signature.Status) {
        return $false
    }

    return $true
}

if ($DistDir -and [string]::IsNullOrWhiteSpace($Version)) {
    throw 'Version is required with DistDir.'
}

if ($DistDir -and $FilePaths -and @($FilePaths).Count -gt 0) {
    throw "Specify either DistDir or FilePaths, not both."
}

if (-not $DistDir -and (-not $FilePaths -or @($FilePaths).Count -eq 0)) {
    if ($FailOnError) {
        throw "Code signing: no DistDir or FilePaths were provided."
    }
    Write-Host "Code signing: no DistDir or FilePaths were provided; skipping."
    exit 0
}

if ($DistDir) {
    if (-not (Test-Path -LiteralPath $DistDir -PathType Container)) {
        throw "Code signing: dist directory not found: $DistDir"
    }
    $DistDir = [System.IO.Path]::GetFullPath($DistDir)
}

$allExes = @()
if ($FilePaths -and @($FilePaths).Count -gt 0) {
    foreach ($path in $FilePaths) {
        if ([string]::IsNullOrWhiteSpace($path)) {
            throw 'Explicit signing input must be a literal file.'
        }
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw 'Explicit signing input must be a literal file.' }
        $resolved = Resolve-Path -LiteralPath $path
        $allExes += Get-Item -LiteralPath $resolved
    }
    $allExes = @($allExes | Where-Object { $_.Extension -ieq ".exe" })
} else {
    $versionedSetupPath = Join-Path $DistDir "spout-put-$Version-setup.exe"
    $versionedPortablePath = Join-Path $DistDir "spout-put-$Version-portable.exe"
    if (-not (Test-Path -LiteralPath $versionedSetupPath -PathType Leaf)) { throw 'Versioned setup EXE is required.' }
    if (-not (Test-Path -LiteralPath $versionedPortablePath -PathType Leaf)) { throw 'Versioned portable EXE is required.' }
    $allExes = @(
        Get-Item -LiteralPath $versionedSetupPath
        Get-Item -LiteralPath $versionedPortablePath
    )
}

$allExes = @($allExes | Sort-Object FullName -Unique)
if (@($allExes).Count -eq 0) {
    Write-Host "Code signing: no matching spout-put EXEs found; skipping."
    exit 0
}

$signingAvailable = $true
$signtoolPath = Resolve-SigntoolPath
if (-not $signtoolPath) {
    $msg = "Code signing: signtool.exe not found; skipping signing."
    if ($FailOnError) {
        throw $msg
    }
    Write-Warning $msg
    $signingAvailable = $false
}

$signingMode = "none"
$azureMetadataPath = ""
$tempAzureMetadataPath = ""
$azureDlibResolved = ""
$pfxPath = ""
$password = ""

if ($signingAvailable) {
    $configuredMeta = if ($AzureSigningMetadata) { $AzureSigningMetadata } elseif ($env:AZURE_SIGNING_METADATA) { $env:AZURE_SIGNING_METADATA.Trim() } else { "" }
    $azureEnvVars = @(
        $env:AZURE_SIGNING_ENDPOINT,
        $env:AZURE_SIGNING_ACCOUNT,
        $env:AZURE_SIGNING_PROFILE
    )
    $azureEnvSetCount = @($azureEnvVars | Where-Object { -not [string]::IsNullOrWhiteSpace($_) }).Count
    $hasAzureEnv = ($azureEnvSetCount -eq 3)

    if (-not $configuredMeta -and $azureEnvSetCount -gt 0 -and -not $hasAzureEnv) {
        $msg = "Code signing: partial AZURE_SIGNING_* environment configuration ($azureEnvSetCount/3 set); set AZURE_SIGNING_ENDPOINT, AZURE_SIGNING_ACCOUNT, and AZURE_SIGNING_PROFILE."
        if ($FailOnError) { throw $msg }
        Write-Warning $msg
        $signingAvailable = $false
    } elseif ($configuredMeta -or $hasAzureEnv) {
        $azureDlibResolved = Resolve-AzureDlibPath -ExplicitPath $AzureDlibPath
        if (-not $azureDlibResolved) {
            $msg = "Code signing: x64 Azure.CodeSigning.Dlib.dll not found (install Microsoft.Azure.ArtifactSigningClientTools); skipping signing."
            if ($FailOnError) { throw $msg }
            Write-Warning $msg
            $signingAvailable = $false
        } elseif ($configuredMeta) {
            if (-not (Test-Path -LiteralPath $configuredMeta -PathType Leaf)) {
                $msg = "Code signing: Azure metadata file not found at $configuredMeta; skipping signing."
                if ($FailOnError) { throw $msg }
                Write-Warning $msg
                $signingAvailable = $false
            } else {
                $azureMetadataPath = (Resolve-Path -LiteralPath $configuredMeta).Path
                $signingMode = "azure"
            }
        } else {
            $signingMode = "azure"
        }
    } else {
        $pfxPath = Join-Path $CodeSigningRepo "secrets\decrypted\certs\socialstream.pfx"
        if (-not (Test-Path -LiteralPath $pfxPath -PathType Leaf)) {
            $msg = "Code signing: neither Azure Artifact Signing nor PFX ($pfxPath) is configured; skipping signing."
            if ($FailOnError) { throw $msg }
            Write-Warning $msg
            $signingAvailable = $false
        } else {
            $password = Resolve-CodeSigningPassword -CodeSigningRepoPath $CodeSigningRepo
            if (-not $password) {
                $msg = "Code signing: WIN_CSC_KEY_PASSWORD missing (env or decrypted build-config.env); skipping signing."
                if ($FailOnError) { throw $msg }
                Write-Warning $msg
                $signingAvailable = $false
            } else {
                $signingMode = "pfx"
            }
        }
    }
}

$failures = @()
$originalPath = $env:PATH
try {
    if ($signingAvailable -and $signingMode -eq "azure") {
        if (-not $azureMetadataPath) {
            $tempAzureMetadataPath = Join-Path ([System.IO.Path]::GetTempPath()) ("azure-signing-metadata-" + [guid]::NewGuid().ToString("N") + ".json")
            $metaJson = @{
                Endpoint = $env:AZURE_SIGNING_ENDPOINT.Trim()
                CodeSigningAccountName = $env:AZURE_SIGNING_ACCOUNT.Trim()
                CertificateProfileName = $env:AZURE_SIGNING_PROFILE.Trim()
                ExcludeCredentials = @()
            } | ConvertTo-Json
            [System.IO.File]::WriteAllText($tempAzureMetadataPath, $metaJson, (New-Object System.Text.UTF8Encoding($false)))
            $azureMetadataPath = $tempAzureMetadataPath
        }
        # Azure Artifact Signing's DefaultAzureCredential reaches for AzureCliCredential. The CLI is
        # installed but its wbin directory is not always on PATH (e.g. a build launched by the harness),
        # and without it the dlib falls back to a cached personal account and fails with AADSTS9002332.
        $azDirectory = Resolve-AzCliDirectory
        if ($azDirectory) {
            $env:PATH = "$azDirectory;$env:PATH"
        }
    }
    if ($signingAvailable) {
        if (@($allExes).Count -eq 0) {
            if ($FailOnError) {
                throw "Code signing: no signable .exe artifacts were found."
            }
            Write-Host "Code signing: no signable .exe artifacts were found; skipping."
        } else {
            Write-Host "Code signing ($signingMode): signing $(@($allExes).Count) EXE artifact(s)..."
            foreach ($file in $allExes) {
                try {
                    if ($signingMode -eq "azure") {
                        Sign-FileAzure -signtoolPath $signtoolPath -dlibPath $azureDlibResolved -metadataPath $azureMetadataPath -filePath $file.FullName -timestampServer $AzureTimestampServer
                    } else {
                        Sign-File -signtoolPath $signtoolPath -pfxPath $pfxPath -password $password -filePath $file.FullName -timestampServers $TimestampServers
                    }
                    $signature = Microsoft.PowerShell.Security\Get-AuthenticodeSignature -LiteralPath $file.FullName
                    if ($signingMode -eq "azure") {
                        # Azure issues 3-day short-lived certs: both public trust and an RFC3161
                        # timestamp are required so signatures stay valid past cert expiry.
                        if ([string]$signature.Status -ne "Valid") {
                            throw "Azure signature is not publicly trusted (status=$($signature.Status), message=$($signature.StatusMessage))"
                        }
                        if ($null -eq $signature.TimeStamperCertificate) {
                            throw "Azure signature is missing an RFC3161 timestamp certificate."
                        }
                    } elseif (-not (Test-SignatureAcceptable -signature $signature)) {
                        throw "Signature check failed (status=$($signature.Status), message=$($signature.StatusMessage))"
                    }
                    $subject = if ($signature.SignerCertificate) { $signature.SignerCertificate.Subject } else { "(none)" }
                    Write-Host "  PASS $($file.Name) (status=$($signature.Status), signer=$subject)"
                } catch {
                    $message = $_.Exception.Message
                    Write-Warning "  FAIL $($file.Name): $message"
                    $failures += [pscustomobject]@{
                        Name = $file.Name
                        Error = $message
                    }
                }
            }
        }
    }
} finally {
    $env:PATH = $originalPath
    if ($tempAzureMetadataPath -and (Test-Path -LiteralPath $tempAzureMetadataPath)) {
        Remove-Item -LiteralPath $tempAzureMetadataPath -Force -ErrorAction SilentlyContinue
    }
}

if ($failures.Count -gt 0) {
    Write-Warning "Code signing: $(@($failures).Count) artifact(s) failed to sign."
    if ($FailOnError) {
        exit 1
    }
}

if ($DistDir) {
    $stableSetupPath = Join-Path $DistDir 'spout-put-setup.exe'
    $stablePortablePath = Join-Path $DistDir 'spout-put-portable.exe'

    if ((Test-Path -LiteralPath $stableSetupPath) -and -not (Test-Path -LiteralPath $stableSetupPath -PathType Leaf)) {
        throw 'Stable setup destination must be absent or a literal file.'
    }
    Copy-Item -LiteralPath $versionedSetupPath -Destination $stableSetupPath -Force -ErrorAction Stop
    if (-not (Test-Path -LiteralPath $stableSetupPath -PathType Leaf)) {
        throw 'Stable setup alias was not created as a literal file.'
    }
    if ((Microsoft.PowerShell.Utility\Get-FileHash -LiteralPath $versionedSetupPath -Algorithm SHA256).Hash -cne
        (Microsoft.PowerShell.Utility\Get-FileHash -LiteralPath $stableSetupPath -Algorithm SHA256).Hash) {
        throw 'Stable setup alias hash mismatch.'
    }

    if ((Test-Path -LiteralPath $stablePortablePath) -and -not (Test-Path -LiteralPath $stablePortablePath -PathType Leaf)) {
        throw 'Stable portable destination must be absent or a literal file.'
    }
    Copy-Item -LiteralPath $versionedPortablePath -Destination $stablePortablePath -Force -ErrorAction Stop
    if (-not (Test-Path -LiteralPath $stablePortablePath -PathType Leaf)) {
        throw 'Stable portable alias was not created as a literal file.'
    }
    if ((Microsoft.PowerShell.Utility\Get-FileHash -LiteralPath $versionedPortablePath -Algorithm SHA256).Hash -cne
        (Microsoft.PowerShell.Utility\Get-FileHash -LiteralPath $stablePortablePath -Algorithm SHA256).Hash) {
        throw 'Stable portable alias hash mismatch.'
    }
}

Write-Host "Code signing: step complete."
exit 0
