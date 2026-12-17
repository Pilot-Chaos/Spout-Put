# Release Playbook (Fixed Download Names)

Use this checklist so `releases/latest/download/...` links keep working consistently across releases.

## Stable filenames (do not change)

- `spout-put-setup.exe`
- `spout-put-portable.exe`
- `spout-put-win64.zip`
- `spout-put-ffmpeg-source-info.zip`

Versioned files change per release, while these stable aliases are uploaded alongside them:

- `spout-put-<version>-setup.exe`
- `spout-put-<version>-portable.exe`
- `spout-put-<version>-win64.zip`
- `spout-put-<version>-ffmpeg-source-info.zip`

Spout Put release kits also ship the companion receiver helpers from the repository: [`receiver/sbs-alpha-unpack.shader`](../receiver/sbs-alpha-unpack.shader), [`receiver/obs/setup-spout-put.lua`](../receiver/obs/setup-spout-put.lua), [`receiver/obs/setup-receiver-spout.lua`](../receiver/obs/setup-receiver-spout.lua), and [`receiver/streamlabs-scene-helper.ps1`](../receiver/streamlabs-scene-helper.ps1), alongside the staged and signed `spout-put-receiver.exe` worker binary inside the app bundle. Release packaging requires the `receiver/obs/setup-receiver-spout.lua` OBS scene-setup script; a missing script fails packaging rather than shipping without it.

The v0.3.0 release also ships the combined release kit `00-spout-put-0.3.0-release-kit.zip` linked from `README.md`: it bundles the Windows installer with the legacy [`sbs-alpha-unpack.shader`](../receiver/sbs-alpha-unpack.shader) and the OBS Lua setup scripts [`setup-spout-put.lua`](../receiver/obs/setup-spout-put.lua) and [`setup-receiver-spout.lua`](../receiver/obs/setup-receiver-spout.lua).

## Preferred one-command flow

From the repository root (note that `release-and-publish.ps1` currently defaults `-Repo` to the upstream repository, so pass `-Repo <owner>/<repo>` explicitly when publishing to your fork):

```powershell
$firefox = (Resolve-Path (Join-Path $env:ProgramFiles "Mozilla Firefox\firefox.exe")).Path
$pluginRepo = (Resolve-Path ..\ninja-plugin).Path
$spoutSender = (Resolve-Path .\native-qt\build\bin\Release\spout_test_sender.exe).Path
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\release-and-publish.ps1 `
  -Version <version> -BuildDir build -FirefoxPath $firefox -Repo <owner>/<repo> `
  -RoomAlphaPluginRepo $pluginRepo -RoomAlphaSpoutSenderPath $spoutSender
```

Start from a configured Release build with `-DVERSUS_BUILD_TESTS=ON` and commit your intended source/version changes before packaging. The release manifest's source-status fields are scoped to `native-qt` plus `receiver/obs/setup-receiver-spout.lua` (`statusScope: native-qt + receiver/obs/setup-receiver-spout.lua`; `snapshotScope` covers the same tracked and untracked non-ignored files at packaging time): modified or untracked files elsewhere in the repository (for example docs or local tooling) do not mark the package dirty, while `release-and-publish.ps1` refuses to release when `native-qt` or `receiver/obs/setup-receiver-spout.lua` has uncommitted or untracked files. Adjust `-BuildDir` and `$spoutSender` if you use a single-config Ninja build (`.\native-qt\build\bin\spout_test_sender.exe`).

This runs:

- A fresh build, packaging, FFmpeg bundle validation/source-info packaging, and code signing (required by `release-and-publish.ps1`; `build-release.ps1` can sign best-effort or with `-RequireSigning`).
- Packaged-application readiness, including browser workflows and two 30-minute soaks.
- Packaged desktop sound/responsiveness and notification workflows (interactive Windows desktop and 64-bit Python 3 with Tk required).
- Packaged update-footer workflows, including GitHub HTTPS checks, Releases link, caching, network failures, timeouts, and shutdown (packages must include Qt's Schannel TLS backend).
- Packaged capture with the optional border interface unavailable, three deterministic local HTTP/JSON fuzz runs, and real MCP control/edge workflows. MCP dependencies are installed from their lockfile with lifecycle scripts disabled.
- Versioned/stable asset identity checks, optional VirusTotal submission, and GitHub publication.

There is no `-SkipFastGate` option in `release-and-publish.ps1`. If you are packaging manually without an adjacent `ninja-plugin` checkout, use the step-by-step flow below and pass `-SkipRoomAlpha` to `run-release-readiness.ps1`.

## 0) Preflight (avoid stale build-dir mixups)

Configure a clean Release build directory with tests enabled:

```powershell
& "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" `
  -S .\native-qt -B .\native-qt\build `
  -G "Visual Studio 17 2022" -A x64 `
  -DVERSUS_BUILD_TESTS=ON `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DCMAKE_PREFIX_PATH=C:/vcpkg/installed/x64-windows
```

## 1) Build release artifacts

Refresh the pinned LGPL FFmpeg bundle before packaging:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\tools\fetch-ffmpeg-lgpl.ps1 -Force
```

Release packaging fails if the FFmpeg bundle is missing, GPL/nonfree, or lacks `libvpx-vp9`. The shipped FFmpeg bundle is runtime-only: `bin/ffmpeg.exe` and the required runtime DLLs; `include/` headers are excluded from the release payload.

From repo root:

```powershell
. .\native-qt\qa\release-source-snapshot.ps1
$snapshot = Get-ReleaseSourceSnapshot -SourceRoot (Resolve-Path .\native-qt).Path
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\build-release.ps1 `
  -BuildDir build -Configuration Release -Version <version> `
  -ExpectedSourceSnapshotSha256 $snapshot.sha256 `
  -ExpectedSourceSnapshotFileCount $snapshot.fileCount `
  -ExpectedSourceSnapshotAlgorithm $snapshot.algorithm
```

VirusTotal behavior during this step:

- `release-and-publish.ps1` requires valid signatures: it passes `-RequireSigning` to `build-release.ps1` and verifies the staged publisher, the packaged `spout-put-receiver.exe`, and both release EXEs before publishing. `build-release.ps1` remains best-effort unless `-RequireSigning` is passed.
- If `VT_API_KEY` is set, release EXEs are submitted automatically (best effort).
- If no key is set, VirusTotal submission is skipped.
- To skip explicitly: add `-SkipVirusTotal`.

Expected outputs in `native-qt/dist`:

- `spout-put-<version>-setup.exe`
- `spout-put-<version>-portable.exe`
- `spout-put-<version>-win64.zip`
- `spout-put-<version>-ffmpeg-source-info.zip`
- `spout-put-setup.exe`
- `spout-put-portable.exe`
- `spout-put-win64.zip`
- `spout-put-ffmpeg-source-info.zip`

## 2) Run the fast gate during preparation

```powershell
$firefox = (Resolve-Path (Join-Path $env:ProgramFiles "Mozilla Firefox\firefox.exe")).Path
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\run-fast-gate.ps1 -BuildDir build -Configuration Release -FirefoxPath $firefox
```

For a prepared self-hosted Windows X64 runner, the **QA Fast Gate** manual dispatch also accepts `validate_release_package=true`. This runs full release readiness against an existing frozen package using `GAME_CAPTURE_RELEASE_PACKAGE`, `GAME_CAPTURE_RELEASE_MANIFEST_SHA256`, `NINJA_PLUGIN_REPO`, and `GAME_CAPTURE_FIREFOX_PATH`. QA runs are manual-only; artifact uploads default off and expire after one day when explicitly enabled. See [local security and QA cost controls](development-security.md).

## 2.5) Configure VirusTotal key (optional)

Use one of:

- Environment variable: `VT_API_KEY`
- Key file: `native-qt/.vt-apikey`
- Key file: repo root `.vt-apikey`

## 2.6) Configure code-signing (required for publish)

`native-qt/qa/sign-artifacts.ps1` signs `spout-put-<version>-setup.exe` and `spout-put-<version>-portable.exe` before copying their stable aliases (`spout-put-setup.exe`, `spout-put-portable.exe`); `build-release.ps1` also signs the staged `spout-put.exe` and `spout-put-receiver.exe` worker. Signing is required when publishing with `release-and-publish.ps1` (`build-release.ps1` can sign best-effort unless `-RequireSigning` is passed). Choose either:

- **Azure Artifact Signing (recommended):** Install `Microsoft.Azure.ArtifactSigningClientTools` (`winget install -e --id Microsoft.Azure.ArtifactSigningClientTools`) and set:
  ```powershell
  $env:AZURE_TENANT_ID        = "<your-entra-tenant-id>"
  $env:AZURE_SIGNING_ENDPOINT = "https://<region>.codesigning.azure.net"
  $env:AZURE_SIGNING_ACCOUNT  = "<your-signing-account>"
  $env:AZURE_SIGNING_PROFILE  = "<your-certificate-profile>"
  ```
  *(Or pass `-AzureSigningMetadata <path-to-metadata.json>` / `AZURE_SIGNING_METADATA`.)*

  Authenticate the Azure CLI with the **Entra ID work/school account** that owns the signing account:
  ```powershell
  az login --tenant "<your-entra-tenant-id>"
  ```
  `sign-artifacts.ps1` adds the standard Azure CLI directory to `PATH` itself, so a build launched
  from a shell without `az` on `PATH` still uses `AzureCliCredential`. A cached personal Microsoft
  account makes signing fail with `AADSTS9002332` (`/consumers` endpoint); sign in with the work
  account or use a service principal (`AZURE_CLIENT_ID` / `AZURE_CLIENT_SECRET`).
- **Local PFX fallback:** Pass `-CodeSigningRepo <path>` and set `WIN_CSC_KEY_PASSWORD` (environment variable or `secrets\decrypted\build-config.env` under `-CodeSigningRepo`).

## 2.7) Run signing manually (optional verification)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\sign-artifacts.ps1 `
  -DistDir .\native-qt\dist -Version <version> -CodeSigningRepo <path> -FailOnError
```

## 2.8) Run VirusTotal manually (optional verification)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\submit-virustotal.ps1 -DistDir .\native-qt\dist -Version <version> -FailOnError
```

## 3) Upload assets to the release

For a manual upload, first complete the packaged release-readiness workflow in the [developer guide](developer-guide.md#testing-and-e2e-workflows). Replace `<tag>`, `<version>`, and `<owner>/<repo>`.

```powershell
gh release upload <tag> `
  .\native-qt\dist\spout-put-<version>-setup.exe `
  .\native-qt\dist\spout-put-<version>-portable.exe `
  .\native-qt\dist\spout-put-<version>-win64.zip `
  .\native-qt\dist\spout-put-<version>-ffmpeg-source-info.zip `
  .\native-qt\dist\spout-put-setup.exe `
  .\native-qt\dist\spout-put-portable.exe `
  .\native-qt\dist\spout-put-win64.zip `
  .\native-qt\dist\spout-put-ffmpeg-source-info.zip `
  --clobber --repo <owner>/<repo>
```

## 4) Publish release (if draft)

```powershell
gh release edit <tag> --draft=false --repo <owner>/<repo>
```

## 5) Links that must keep working

- `https://github.com/<owner>/<repo>/releases/latest/download/spout-put-setup.exe`
- `https://github.com/<owner>/<repo>/releases/latest/download/spout-put-portable.exe`
- `https://github.com/<owner>/<repo>/releases/latest/download/spout-put-win64.zip`
- `https://github.com/<owner>/<repo>/releases/latest/download/spout-put-ffmpeg-source-info.zip`

## Troubleshooting

- `signtool` reports no matching certs:
  - Use `native-qt/qa/sign-artifacts.ps1` with `-CodeSigningRepo <path>` (it signs directly with your PFX file and password rather than relying on a certificate store selector).
  - Verify `WIN_CSC_KEY_PASSWORD` is set or present in your `build-config.env`.

- VirusTotal `curl` TLS error `SEC_E_NO_CREDENTIALS`:
  - Clear proxy env vars before running VT:
    ```powershell
    Remove-Item Env:HTTP_PROXY,Env:HTTPS_PROXY,Env:ALL_PROXY,Env:http_proxy,Env:https_proxy,Env:all_proxy -ErrorAction SilentlyContinue
    ```
  - Re-run the VT step:
    ```powershell
    powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\submit-virustotal.ps1 -DistDir .\native-qt\dist -Version <version> -FailOnError
    ```

## Post-release follow-up

- Verify every uploaded asset's SHA-256 and size against the local artifact, including stable aliases, and publish `SHA256SUMS.txt` with the release.
- Update release notes to document what changed and what was validated for that version.
- Sync [docs/gitbook/](gitbook/README.md) if any user-facing UI, CLI flag, or shader behavior changed.
