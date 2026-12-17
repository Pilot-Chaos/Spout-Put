# Building and validating Spout Put

These commands cover Windows development, unit tests, and packaged application validation workflows. Read [CONTRIBUTING.md](../CONTRIBUTING.md) before contributing.

## Build (Windows)

Prerequisites:

- Visual Studio 2022 or newer (C++20; `native-qt/tools/vs18-env.cmd` targets Visual Studio 18)
- CMake 3.24+
- Qt 6 (`Widgets`, `Network`; plus `Test` when `-DVERSUS_BUILD_TESTS=ON`)
- vcpkg (or Qt 6 on `CMAKE_PREFIX_PATH`)
- Ninja or Visual Studio CMake generator

CMake builds both `game-capture` (`OUTPUT_NAME "spout-put"`, producing `bin/spout-put.exe` with Ninja or `bin/Release/spout-put.exe` with multi-config Visual Studio generators) and `spout-put-receiver` (`spout-put-receiver.exe`, the out-of-process hardware receiver worker), fetching `mbedtls`, `libdatachannel`, `spdlog`, `cxxopts`, `opus`, and `Spout2` via `FetchContent`.

If building from a shell without Visual Studio on `PATH`, run via `.\native-qt\tools\vs18-env.cmd` (or a VS Developer Prompt). Stage the pinned LGPL FFmpeg bundle before building so post-build copies it into `<bin>/ffmpeg`:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\tools\fetch-ffmpeg-lgpl.ps1
```

Configure, build, and run all 67 CTest targets (covering sender capture/encoding, sender worker startup, SBS alpha packing/unpacking, GPU compute passes, receiver worker lifecycle, RTP reorder/NACK, AV1 depacketizer, viewer signaling, headless `--receive` CLI, multistream UI, codec probe/fallback, scene setup, local control server, and Spout capture):

```powershell
cmake -S native-qt -B native-qt/build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DVERSUS_BUILD_TESTS=ON `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build native-qt/build
ctest --test-dir native-qt/build --output-on-failure
```

## Testing and E2E Workflows

Primary QA scripts and gates live in `native-qt/qa/`, `native-qt/e2e/`, and `native-qt/package.json`.

### Packaged desktop & audio workflows

Release readiness can run the packaged Windows desktop workflow, checking unwanted sound requests, source selection/removal, FFmpeg failure responsiveness, local diagnostics, H.264/VP9 GUI streaming with browser playback, and tray reminders. It requires Node.js/Playwright and installed Google Chrome, an interactive Windows desktop, and 64-bit Python 3 with Tk support. Its runner installs pinned observer dependencies into `native-qt/.cache/desktop-ui-python` on first use. Close existing Spout Put sessions before running it; the workflow restores application preferences afterward.

Audio encoding playback can be checked with `native-qt/e2e/audio-settings-packaged-e2e.js` against a complete package and `spout_test_sender.exe`; `--only=boundaries` exercises the bitrate limits and `--only=simultaneous` verifies experimental and Opus fallback receivers connected to the same publisher. `audio-settings-desktop-e2e.py` covers saved preferences, collapsed controls, restart, and actual Chrome playback, with `--codec=pcm` or `--red`.

For decoded audio, delay, frame counters, reconnects, and sustained resource measurements:

```powershell
node native-qt/e2e/audio-quality-packaged-e2e.js `
  --publisher=C:\path\to\packaged\spout-put.exe `
  --output=native-qt/qa/reports/audio-quality `
  --cases=opus,pcm,red --soak-seconds=600 --cycles=10 --gpu=true --reconnect=true
python native-qt/e2e/audio-quality-analyze.py native-qt/qa/reports/audio-quality
```

Run capture workflows sequentially: competing fixtures can contaminate audio and performance measurements. The analyzer requires NumPy/SciPy and writes decoded WAV files plus waveform and memory measurements. Its independent Web Audio track timing does not establish HTML video lip sync or physical speaker/display latency. Use `--record=true` for a separate recorded-frame identity check; recording adds load and should be kept separate from performance comparisons. The desktop workflow's optional `--record-system-audio` records Windows output during UI actions and requires SoundCard and NumPy in its Python environment. For repeated GUI starts/stops, use `native-qt/e2e/quality-gui-cycles.py` (`analyze-gui-cycles.py` summarizes the measurements).

The desktop workflow can also exercise Windows 10's missing optional borderless capture interface in the real app. Frame capture, H.264/VP9 encoding, and browser playback still run normally:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\e2e\run-desktop-ui-e2e.ps1 `
  -PublisherPath C:\path\to\packaged\spout-put.exe `
  -ProbeHelperPath .\native-qt\build\bin\ffmpeg_probe_hang_helper.exe `
  -DenyBorderlessInterface
```

On Windows 11, use `-ObserveCaptureCompatibility` instead to verify the supported borderless API path. Fault injection covers the missing-interface condition; it does not replace execution on a Windows 10 host.

### Fast gate and release readiness

Fast gate:

```powershell
$firefox = (Resolve-Path (Join-Path $env:ProgramFiles "Mozilla Firefox\firefox.exe")).Path
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\run-fast-gate.ps1 `
  -BuildDir build -Configuration Release -FirefoxPath $firefox
```

Release readiness (pass `-SkipRoomAlpha` if you are not running the legacy upstream OBS native-plugin room-alpha check against an adjacent `ninja-plugin` checkout):

```powershell
$package = (Resolve-Path .\native-qt\dist\spout-put-<version>-win64).Path
$publisher = Join-Path $package "spout-put.exe"
$manifest = Join-Path $package "release-artifact-manifest.json"
$manifestSha256 = (Get-FileHash -LiteralPath $manifest -Algorithm SHA256).Hash.ToLowerInvariant()
$firefox = (Resolve-Path (Join-Path $env:ProgramFiles "Mozilla Firefox\firefox.exe")).Path
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\qa\run-release-readiness.ps1 `
  -BuildDir build -Configuration Release -PublisherPath $publisher `
  -ArtifactManifestPath $manifest -ArtifactManifestSha256 $manifestSha256 `
  -FirefoxPath $firefox -SkipRoomAlpha
```

### Packaged signaling and interoperability npm scripts

```powershell
cd native-qt
npm run e2e:signaling-regressions
npm run e2e:signaling-regressions:negotiation:edge
npm run e2e:signaling-regressions:lifecycle:edge
npm run e2e:control-center:edge
npm run e2e:control-center:firefox
```

The signaling regression workflow runs a staged `dist/spout-put-*-win64/spout-put.exe` against a local VDO-compatible WebSocket server and a real Edge/Firefox WebRTC peer. It covers initial-offer timing, duplicate offer requests, stale answers, data-channel setup, VP9 capability activation, and failed-peer ICE restart recovery. The Control Center workflows use the VDO.Ninja director page. Commands resolve the package matching the version in `CMakeLists.txt`, verify its release manifest, and bind `spout_test_sender.exe` from the build directory recorded in that manifest (pass `-- --build-dir=<directory>` only to override that binding explicitly). The Firefox Control Center workflow selects VP9 and disables the H.264-only room LQ tier because Playwright's Firefox runtime does not expose platform H.264; the Edge workflow covers default H.264.

Note that `e2e:ninja-plugin-alpha` and `e2e:room-alpha-ninja-plugin` in `native-qt/package.json` are legacy upstream checks for the VDO.Ninja native OBS plugin (`ninja-plugin` sibling checkout), separate from Spout Put's primary SBS alpha + `obs-shaderfilter` path.

## Releases

Use the [release playbook](RELEASES.md) for the exact release checklist, including fixed asset names, signing commands, VirusTotal commands, and troubleshooting.

## Developer security and QA cost controls

[Install the local commit/push secret guards](development-security.md) in each clone. GitHub QA workflows are manual-only on self-hosted Windows runners, with optional one-day artifact uploads. Routine changes do not start hosted QA jobs or nightly soaks.

## UI presets and share links

The main window keeps per-collaborator state in two preset kinds, both stored in the same `QSettings` INI as the rest of the UI:

- **Connection presets** (6 by default, growing by 6 to 24) hold stream/URL, room, password, label, audio source, mic selection, and a quality snapshot. Identity blobs are DPAPI-protected with the same key as output profiles. Clicking a slot applies it; right-click renames, overwrites, clears, or removes empty trailing slots; `Ctrl+1..9` applies the first nine.
- **Quality presets** (3 built-in chips: `Full-screen collab`, `Balanced`, `Avatar overlay`, plus custom slots up to 9) are a sticky override layer: applying one changes resolution, FPS, bitrate, and encoder mode without dirtying the connection preset, shown as `Name · Quality` above `GO LIVE`. *Use preset quality* drops the override. An unavailable encoder mode falls back to `auto` and marks the chip with `*`.

Both bars follow the normal live lock (`configControlsEnabled_`), so a preset cannot be applied while streaming. *Reset to Defaults* clears the presets with the rest of the settings.

Share links work before streaming: *Copy Link* derives the viewer URL from the fields (core link wins while live) and warns when the copied link would no longer match. *Open Link* reads a collaborator link from the clipboard and opens a new `gc_<8 hex>` push URL reusing its room and password; invalid clipboard text is discarded with a short notice. None of this touches the capture pipeline.
