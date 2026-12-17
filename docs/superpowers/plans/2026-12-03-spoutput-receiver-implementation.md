# Spout Put 0.3 Receiver Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use subagent-driven-development (recommended) or executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.
>
> **Execution:** This plan runs as the AgentTeams `spoutput-receiver` DAG; each task maps to one quality-gated task with TDD evidence and a Basic Memory note.

**Goal:** Add a native VDO.Ninja receiver that decodes H.264/HEVC/AV1 with hardware acceleration, unpacks side-by-side alpha on the GPU, and publishes each stream as a Spout2 sender for Streamlabs Desktop, with per-stream audio and CLI control.

**Architecture:** One Qt-free worker process per active stream performs viewer signalling, WebRTC receive, hardware decode, one compute-shader unpack pass, SpoutDX send, and WASAPI render. A Qt supervisor in `spout-put.exe` owns workers through JSON lines over stdio and a kill-on-close job object. The parent UI, settings, CLI, local control, and diagnostics stay in the existing app.

**Tech Stack:** C++20, Qt 6 Widgets/Network/Test, libdatachannel (pinned), FFmpeg LGPL DLLs, Media Foundation, D3D11, DirectCompute, SpoutDX, WASAPI.

**Spec:** `docs/superpowers/specs/2026-12-03-spoutput-receiver-design.md`

## Global Constraints

- TDD is mandatory for all production code: write the failing test, run it and confirm the expected failure, write the minimal code to pass, run the full CTest suite, then commit. Spikes are throwaway probes and are not product code.
- Every task ends with a Basic Memory note under project `knowledge`, path `projects/spout-put/receiver/<task-slug>.md`, containing what was built, what was learned, test commands/results, and any decision or trap. Use `bm_write`; if the tool is unavailable, write the note to `.research/0.3-receiver/kb-<task-slug>.md` and say so in the task output.
- Windows 10 build 20348+ for Streamlabs Application Audio Capture; older builds degrade to per-child device routing.
- No CPU software decode. Media Foundation first, FFmpeg D3D11VA fallback, named failure after both.
- Straight alpha only. Spout format `B8G8R8A8_UNORM`, never `_SRGB`. No premultiplied output option in 0.3.0.
- No VP9 receive. H.264, HEVC, AV1 only.
- Token value is exactly `packed-sbs-v1`; extra data only in sibling `alpha_meta`.
- Publisher sends packed frames unconditionally; the receiver acks. Do not add ack gating to the publisher.
- Default active cards 8, maximum 16, warning above 8. Recommend 30 fps for large groups.
- Buffer effective value is `max(global, per-card)`, range 0–250 ms, default lowest measured stable value.
- Spout sender names are `SpoutPut: <label>`, unique, stable across restart. Release on stop.
- Spout runtime tests run from outside `<outside-restricted-tree>`; the tree denies sender-registry writes.
- Build both the tests and the application: `cmake --build native-qt/build --target game-capture` as well as the test targets. `game-capture` compiles `versus_app.cpp` directly and does not link `versus-lib`, so a test-only build can hide a missing library link (t15 hit LNK2019 while tests stayed green).
- Logs: reuse `%LOCALAPPDATA%\SpoutPut\logs` and the existing spdlog format. Workers get `logs\receiver\card-<i>-<uuid>.log` with a 4×16 MB rotating sink. Never log passwords, TURN credentials or raw full URLs.
- Remote hardware: local testing is NVIDIA only; AMD/Intel validation is remote and log-driven, so `issue_report` must carry the GPU vendor/driver, decoder backend and capability report.
- Lint: use `native-qt/qa/lint-receiver.ps1` (clang-tidy 22.1.3 from Visual Studio LLVM) on new receiver sources. Actionable findings are fixed or recorded; do not add a repo-wide `.clang-format` or reformat untouched files.
- Review: before release, a reviewer who did not implement the feature reviews the whole branch for design, conventions, readability and simple/readable comments. Blockers become repair tasks.
- Configure with the cached FetchContent sources: the normal cmake flags plus `-DFETCHCONTENT_SOURCE_DIR_MBEDTLS=<repo>/native-qt/build-ci/_deps/mbedtls-src`, and the same for `LIBDATACHANNEL`, `SPDLOG`, `CXXOPTS`, `OPUS`, `SPOUT2`. A plain configure re-clones mbedtls and fails on submodules.
- Test: `ctest --test-dir native-qt/build --output-on-failure` under the same vcvars shell.
- Baseline suite: run `native-qt/qa/cleanup-spout-tests.ps1` before **every** build and ctest invocation. The Spout tests leak `test_spout_capture.exe`/`spout_test_sender.exe` on every run, not only after a crash; the residue causes SEGFAULT, `BAD_COMMAND`, or LNK1104 when the image is locked. A leaked `ffmpeg_encoder_stall_helper.exe` can also hold `build/bin/ffmpeg` and break post-build staging, so the cleanup allow-list must cover the FFmpeg helpers too (t36). With cleanup, two consecutive full runs were 100% green (41/41). A separate failure can still come from MFT contention with a running Spout Put instance (`SetOutputType hr=0xc00d6d76`), or from the FFmpeg batching test failing `worstSteadyLag <= 2`; retry, or close that app. The underlying `GetSpout()` SEGFAULT remains a pre-existing test bug; cleanup contains it, it does not fix it. `MainWindowTest::testFfmpegAlphaStatusMessaging` fails only when the FFmpeg bundle is not staged.
- AgentTeams completion: `commandsRun` must contain exactly the verify commands, with no extra `git commit` row. Put commit hashes in the output instead.
- Debugging/discovery is in scope when it blocks the brief. Reproduce, inspect any file/log, isolate the root cause, and document the evidence. `inScope` governs **writes**, not diagnosis: if the correct fix needs files outside your declared scope, do not fail, do not ship a placeholder, and do not label it "out of scope" — report the root cause, evidence, and proposed files/contract to the captain for a scope amendment or a follow-up task.
- Scene helper: `-SelfTest` covers 23 scenarios with no Streamlabs mutation, but no live `-Apply` has been run. Close it with the throwaway "Spout Put Test" scene and the user watching before any release claim; the mock proves ordering/payloads, not Streamlabs commit behavior.
- Parallel component builds: `native-qt/CMakeLists.txt` includes `native-qt/cmake/receiver/<component>.cmake` OPTIONAL for `audio`, `av1`, `decoder`, `opus`, `render_ui`, `sbs_shader`, `spout_sender`, `viewer` and `worker` (nine fragments; the original plan listed six). Each component task owns exactly its fragment and sources; do not edit the shared `CMakeLists.txt`.
- FFmpeg coordination: long fixture/test encodes take `qa/lock-run.ps1 -Name ffmpeg`; never `Stop-Process -Name ffmpeg` or `taskkill /IM ffmpeg.exe` (kill the PID you started). The Windows PowerShell 5.1 used by the gate has an empty `$PSModulePath`, so `Get-FileHash` is unavailable; hash via `System.Security.Cryptography.SHA256`. Verify cmdlets under `powershell`, not `pwsh` (same class as the `ConvertTo-Json -AsArray` trap).
- File-edit hygiene: use the `edit` tool for multi-line changes. Never build a file with `Set-Content` + a line pipeline + `-NoNewline` (it joins lines without separators and flattens files); never trust a CRLF-sensitive multi-line replacement without grepping the result. Verify the changed hunk after every edit.
- Shell hygiene: at the start of every task, close/reset the shell and start a fresh shell session; do not reuse a previous task's shell, current directory or environment. `exit 0` resets the persistent shell if available; after a reset the cwd returns to the harness workspace, so re-pin the worktree by absolute path before any build. If a shell behaves oddly, reset it before diagnosing the code.
- Build/test locking: `qa/lock-run.ps1` uses one `buildtest` mutex for build, ctest and long ffmpeg batches (a relink must not overlap a running test) and a separate `lint` mutex. It also points TMP/TEMP at `<repo>/untracked/tmp` because this environment denies child-process writes under the process temp directory; a bare `ctest` without this wrapper can fail QTemporaryDir/ffmpeg children.
- Shared-worktree hygiene: never leave a staged A/B revert in the shared tree; use `git stash` or a separate worktree for measurements. Commit explicit paths, never `git commit -a`; a concurrent `-a` swept a packer revert into an unrelated commit this session and had to be restored byte-for-byte.
- Repair proof policy: every repair slot must be shown red by reverting the fix, with the wrong value named in the failure (mutation probe), before the green run counts. A green suite against code that never changed is not proof; this session produced three such false "fixes" (stopReceiveWorkers, temporary-settings guards, Stop-while-Starting predicate) before the probe caught them.
- Concurrent tasks: wrap `cmake --build` and `ctest` in `native-qt/qa/lock-run.ps1` (`-Name build|ctest|lint`). It serializes execution but not source edits, so a build can transiently fail on another task's mid-edit file; recheck after that task commits and do not attribute a transient C3861/LNK error to your change.
- Test scheduling: do not run `SpoutCaptureTest` concurrently across members. Two ctest processes at once reproduce `hasOpaque` false, SEGFAULT, and Media Foundation encoder setup failures; the test passes standalone. Serialize test runs, or exclude `SpoutCaptureTest` from per-task gates and run it on its own with the machine quiet.

## Resume after restart

- The human paused the team before a system restart. Do not dispatch or claim new work until the human explicitly resumes.
- Team resumed 2026-12-04. The cancelled 10b/c/d chain was recreated as `t93` (10b video), `t94` (10c audio, after t93) and `t95` (10d AV1/HEVC proof, after t94). `t87`/`t88` remain complete. 10b/10d must crop the visible frame (HEVC coded 384x256 for 320x180) before SBS/Spout.
- SBS geometry correction: `t93` completed but its fixture treated SBS as 2W×2H. Confirmed rule is 2W×H packed, W×H display, and the Spout output must be the sender client's selected W×H; opaque (SBS off) is W×H. `t96` (worker, `d1d61c3`) and `t97` (unpacker, `f639b5a`) enforce it at 720p/1080p. t96 exposed that the opaque path used `split=1.0` and lost the last column; `t100` adds a true opaque pass-through. `t98` (10c audio) and `t101` (10d AV1/HEVC + opaque proof) follow; cancelled `t99` is superseded.
- Current code head at resume: `6d86a9d` plus t93 `a73afda`, t96 `d1d61c3`, t97 `f639b5a`, and docs. The foundation and wave-1 gates were green before the pause.

## Environment facts

- OBS Studio 33.0.1 is installed and its source is cloned at `<repo>/untracked/dev-resources/obs-studio-33` for reference. Its `win-spout.dll` plugin is present; use it as a second Spout consumer alongside Streamlabs.
- The FFmpeg LGPL SDK headers and import libs are cached at `native-qt/tools/receiver_spikes/decode/.deps/ffmpeg-sdk` (gitignored). Task 6 stages the needed subset for the product build; the runtime DLLs still come from the pinned bundle.
- AV1 hardware encode/decode is present on the GPU. A Store repair later installed Microsoft.AV1VideoExtension 2.0.35.0; the MF AV1 decoder now enumerates and decoded 60/60, but its MFT reports `d3d11=0` (not D3D11-aware), so the hardware-only policy rejects it. FFmpeg D3D11VA remains the AV1 path and decoded AV1 60/60 in P0-B.

## Implementation handovers

- Task 10 must call `setPassword` and `setSalt` from the parsed `ReceiveUrl` before the first `requestStream`, then confirm whether sibling/subdomain links need a hostname-derived default salt; the service derives salt from `location.hostname`.
- Task 10 RTP edges: wrap the depacketizer call in a per-frame try/catch. H.264/H.265 depacketizers throw on malformed packetization, and `push()` does not catch, so one bad packet can abort the rest of that RTC batch (libdatachannel logs and recovers via NACK/keyframe, but the worker should contain it). Also guard feedback when `lastSsrc == 0` (stream starts with an RTX packet) so the first PLI/NACK never carries SSRC 0.
- Task 10 RTP edges: pass the exact codec into `RtpReorderBuffer` when wiring the worker. The current buffer is codec-agnostic when deciding whether a packet is a continuation, so a start whose bytes coincidentally match the other codec's continuation pattern is held conservatively and repaired by the keyframe request.
- Task 10 RTP wiring: `attach()` takes the media-handler slot and consumes RTP while preserving RTCP in the message vector, so chain `RtcpReceivingSession` **after** `attach()`; the chain runs tail first, so the session still sees raw RTP and reports RR. Incomplete frames are never fed to libdatachannel's depacketizer; a lost frame costs that frame plus a PLI. The buffer raises a one-shot keyframe flag; the caller must pace the PLI it sends.
- `versus-receiver-protocol` links `datachannel-static` PUBLIC with `RTC_ENABLE_MEDIA` for the depacketizers. Keep the receiver target and tests linked to it.
- During the logging pass: use `std::size_t{16} * 1024 * 1024` for the worker log sink size (the literal `16 * 1024 * 1024` widens an int multiply); cap the stderr buffer like stdout (64 KiB); and after logging a `QtFatalMsg`, call `std::abort()` to match Qt's default rather than only writing critical.
- `native-qt/tests/signaling_lifecycle/rtc/rtc.hpp` is a hand-written MSVC-only stub; clang-tidy cannot parse it (`connectionTimeout` default member initializer). The lint script filters those compile-database entries. Any future clang tooling over that directory will hit the same stub.
- Supervisor tests: declare captured locals before the supervisor object that emits into them; a late stderr read during destruction can write through a dangling reference (t51 saw STATUS_HEAP_CORRUPTION after all assertions passed). A crash-once fake also needs an out-of-process marker because per-process state resets on restart.
- SPDLOG wide filenames are fixed in t55/t56: `SPDLOG_WCHAR_FILENAMES` is PUBLIC, the `utf8_paths.h` boundary converts both sinks and crash-reporter paths, and the lifecycle test uses `spdlogFilename`. A full build is green.
- Full gate 2026-12-03 at `22542a4`: full build exit 0; lint 0 across 11 sources; `ctest -E MainWindowTest` 42/43 with `SpoutCaptureTest` segfaulting in-suite and passing isolated in 93.27 s; cleanup clean. Treat Spout as a separate quiet run, not a receiver failure.
- Final review R1-R12 and F1-F4: R1-R4 by t57-t60, R5-R12 by t62-t64, F1/F3 by t65, F2/F4 by t66; t61 internally reviewed R1-R4 (repaired). Accepted residuals: a multi-slice access unit that loses its leading slice is concealed rather than dropped; R8 counts delivery failures without a log line; R11 has no runtime red because the old overflow was the terminator; a lost marker delays the next frame by one buffer window before re-anchoring.
- Receiver CLI/UI gate 2026-12-04 at `a8d9326`: full build exit 0; all 57 CTest suites pass in split runs (1-32, 33, 34-45, 46 isolated, 47-57; SpoutCaptureTest 91.78 s, MainWindowTest 37.10 s); lint exit 0 with two pre-existing audio-header warnings; cleanup clean. Remaining before release: external review package, installer/packaging, packaged E2E/soak. Known gaps: WorkerStats has no decode_ms; GUI local-control receive hooks are unwired; supervisor card slots are not removed when a UI card disappears (bounded 8/16); no Reconnecting UI state; capture-side GAME_CAPTURE_* flags are not renamed.
- Receiver core gate 2026-12-04 at `910b397`: full build exit 0; `ctest -E MainWindowTest` 54/54 including Spout; MainWindowTest 33.81 s; lint exit 0 with two pre-existing audio-header warnings; cleanup clean. Worker video/audio/opaque, viewer session (real answer ports), AV1/HEVC 720p and receive-side codec rejection are proven. Remaining receiver work: live UI wiring, CLI/local control/congestion, installer/packaging, packaged E2E/soak.
- Foundation gate 2026-12-03 at `6742d16`: full build exit 0; lint 0 across 11 sources; `ctest -E MainWindowTest` 43/43 including `SpoutCaptureTest`; cleanup clean. The repaired foundation is closed.
- SLOBS: a new Spout source defaults to "Use first available sender". Manual setup and the helper must pin the exact sender name; otherwise two sources can bind the same first sender and the wrong stream appears. The receiver's `GetName() == requested` check is the other half of this guard.
- User decisions (2026-12-03): keep the current no-parent-hosted-sender split unless live testing proves otherwise; schedule mediums/lows only after t44, then as three file-disjoint parallel tasks; keep the 1000 ms stop hold for now and shrink it after live testing if it only affects teardown. The crash-restart clear is one all-transparent frame before content, not a 1 s hold.
- Task 10 audio: `receive_media_pipeline.h` is video-only and `receiver_main.cpp` currently swallows `set_audio`; wire the audio track and renderer there.
- Coded vs visible size: FFmpeg can return a coded texture larger than the visible frame (HEVC 320x180 decodes to a 384x256 texture; the visible 320x180 is SPS cropping). DecodedFrame/worker, the SBS unpacker geometry and the Spout sender sub-rect must use the visible crop, not the coded texture size, or Streamlabs shows padded margins. Tests may assert coded size bounds but must separately assert the visible crop.
- Task 9/10 audio: **shipped** - `versus-receiver-audio` is linked into `spout-put-receiver`, `receiver_main.cpp` handles `set_audio` and the audio path renders through WASAPI (this paragraph records the state before Task 10 landed; `Av1Depacketizer` is wired directly into `receiver_worker.cpp`, while `ReceiveMediaPipeline` reorder/NACK integration for AV1 remains in `docs/receiver-deferred-features.md`). Task 10 must wire decoded audio, `--test-tone` and the per-second stats cadence. The one lint warning in `window_audio_capture_core.h:103` is pre-existing and outside the audio-renderer task.
- Task 6 decoder status: FFmpeg D3D11VA is the verified live path on this machine for H.264, AV1 and HEVC (RTX 5070 Ti). The earlier AV1/HEVC skips were false negatives: AV1 needs at least a 128x128/5-frame fixture, HEVC needs 320x180/5 (64x64 is below the decoder's useful size); t86/t87 cover both. MF is selection-tested only because the registered H.264 MFT is not sync D3D11-aware here. 0.3.0 decision: MF is used only where a synchronous D3D11-aware MFT exists; built-in async MFTs fall back to FFmpeg D3D11VA, and the async MF event pump is a post-0.3 item. `selectBackend` over injected capabilities is the MF test seam; do not claim live MF decode from the green selection suite.
- Task 8/10 Spout: use `.research/0.3-receiver/spoutdx-sender-plan.md`. ReleaseSender zeroes the name; never send after release. Clear for 1000 ms before release; use the sub-rect `SendTexture(tex,0,0,W,H)`; send from a dedicated thread and count real frames; assert `GetName() == requested` and fail on `_1`. No parent-hosted clear sender: on crash the supervisor reaps and frees the name, and a restarting worker clears before content. The sender keeps one frame in flight, so the caller must double-buffer. For readback tests use `ReadTexurePixels(GetSenderTexture(), ...)` after `ReceiveTexture()`; `ReceiveImage()` in the same connect never gets staging textures because `ReceiveTexture()` consumes the update pass.
- Task 7 shader: use `.research/0.3-receiver/sbs-unpack-test-plan.md` (15-row parity table, NV12/P010 reference math, harness, split/limit edge cases). The wire mask is 220 codes for 256 alphas; alpha parity is native-vs-OBS, not alpha recovery. Padded decode height must be checked at decode init because the bundled FFmpeg has no headers for an in-repo measurement.
- Task 11/12 UI/CLI: use `.research/0.3-receiver/receive-ui-cli-plan.md`. The tab is a single `setCentralWidget` edit; `test_main_window.cpp` is excluded from routine suite runs and must be run explicitly once the tab lands. `tools/mcp/server.mjs` cited by app-arch.md does not exist here, so do not scope Task 12 against it. [status: it exists now - `native-qt/tools/mcp/server.mjs` ships with the profile and is documented in `docs/ai-control.md`; the note above records the state when Task 12 was planned.] `/receive` must not reshape `issue_report`.
- Task 5 AV1: use `.research/0.3-receiver/av1-depacketizer-plan.md`. No payload descriptor; parse the aggregation header and OBUs, add `obu_has_size_field`, use marker/timestamp/timeout for the frame boundary, and keep Z/Y continuity per temporal unit. The dependency descriptor is an RTP header extension, so its reader belongs in Task 4's raw-RTP handler; Task 4 does not implement it yet. The 13-row vector table and `refs/check-vectors.ps1` are machine-checked.
- `versus_app.cpp` no longer uses `std::map`; remove the now-unused `<map>` include during the next pass that touches that file (t30 nit, non-blocking).
- `receive_url.h` currently carries inline hash/encode helpers pulling `<mbedtls/md.h>` into every TU. That exists because `test_vdo_signaling_lifecycle` compiles `vdo_signaling.cpp` alone and the repair could not edit CMake. A later cleanup can move them to a `.cpp` and link the target; do not duplicate the derivation before then.

## Reference sources

- WebRTC AV1 RTP depacketizer (Chromium): `https://source.chromium.org/chromium/chromium/src/+/main:third_party/webrtc/modules/rtp_rtcp/source/video_rtp_depacketizer_av1.cc`
- Chromium D3D11 video decoder: `https://source.chromium.org/chromium/chromium/src/+/main:media/gpu/windows/d3d11_video_decoder.cc`
- Chromium AV1 decoder: `https://source.chromium.org/chromium/chromium/src/+/main:media/gpu/av1_decoder.cc`
- OBS Studio 33.0.1 decode path (local clone at `<repo>/untracked/dev-resources/obs-studio-33`), media-source only: `shared/media-playback/media-playback/decode.c`, source `https://github.com/obsproject/obs-studio/blob/33.0.1/shared/media-playback/media-playback/decode.c`. Browser Source AV1 is Chromium, not this file.
- Streamlabs local JSON-RPC API docs: `https://streamlabs.github.io/streamlabs-desktop-api-docs/`
- Spout Put's own SBS shader: `receiver/sbs-alpha-unpack.shader`

Read these for the protocol or GPU path; do not vendor Chromium code.

## Review Focus

1. **Salt/password mismatch** connects but never receives an offer. The card must reach `Failed: salt/password mismatch`, not sit on `Starting`. Covered by Task 2 (de-salt/parse) and Task 10 (first-frame watchdog).
2. **Decoder texture contract** (array slice, format, dimensions) must be asserted; a wrong slice or `_SRGB` texture produces black or washed-out output.
3. **Alpha parity** must stay within one code of the OBS shader and the reference math, including limited-range expansion, gain and lift.
4. **Sender lifecycle**: a stop or crash must clear the frame, release the name, and reconnect the same Streamlabs source on restart without `_1`.
5. **Audio capture targeting**: the 1×1 window must be visible to Streamlabs, and mute must be in-child gain so captured audio silences correctly.

## P0 findings (t9, SpoutDX)

- SpoutDX `SendTexture(ID3D11Texture2D*)` delivered straight BGRA plus alpha to Streamlabs 1.22.5. A fresh Spout2 Capture source opened in `Default` composite mode and showed transparency with no tuning; the four transparent corners and the ramp's left edge were correct, and the opaque circle was clean.
- The probe registered as `SpoutPutProbe` with no `_1` suffix, sent 9001 frames with 0 failures, and SpoutReceiver saw the receiver's background through the `A=0` pixels.
- Probe ran from `<outside-restricted-tree>/spoutdx-probe`, confirming the registry constraint.
- Consequence: no SpoutLibrary readback fallback is needed; SpoutDX is the shipping output path.

## P0 findings (t10, decode probes)

- FFmpeg D3D11VA decoded H.264, HEVC and AV1 at 60/60 frames on the test host. AV1 requires the explicit `"av1"` decoder; `avcodec_find_decoder()` returns software `libdav1d`, which has no D3D11 path.
- Media Foundation decoded H.264 in-box, HEVC only with the installed HEVC Video Extension, and AV1 not at all (`MFTEnumEx` returned zero AV1 decoders). MF AV1 therefore adds a Store dependency and cannot be the guaranteed path.
- Decode policy: Media Foundation first for H.264 and HEVC where the MFT exists, FFmpeg D3D11VA for AV1 and as the fallback for every codec. FFmpeg D3D11VA is hardware decode, not CPU.
- FFmpeg's decoder pool is fixed at ~20 slices for 3840×1080; a requested 4-slice `AVHWFramesContext` was ignored because these decoders advertise `HW_DEVICE_CTX`. Budget ~119 MiB per 3840×1080 stream, not 24–36 MiB. Eight streams are comfortable; sixteen need a VRAM check and the measured capacity warning.
- Decoded height is padded (368 or 384 for a 360-line source; MF returns 360). The unpack shader must crop to the display height.
- Load FFmpeg with `LoadLibraryEx`/`GetProcAddress`; static imports plus `/DELAYLOAD` left `avcodec`/`avformat` in the import table and killed the process with `0xC0000135`.
- Do not call `avcodec_get_hw_frames_parameters` (faulted in `avcodec-62`); build the frames context explicitly.
- Send-side check: `video_encoder.cpp:1938-1953` routes AV1 and HEVC to the in-process Media Foundation **encoder** MFT unless FFmpeg or an explicit vendor is forced, with the FFmpeg child as fallback (`:2109-2131`). That is an encoder transform and does not imply an AV1 **decoder** MFT exists; on this host none is registered, so AV1 decode uses FFmpeg D3D11VA on the same GPU hardware.

## P0 findings (t11, viewer probe)

- Live `wss://wss.vdo.ninja`: joinroom with and without a password returns a listing; an unsalted room ID is accepted. `play` for a stream that does not exist produces **no reply at all** — the silent failure is measured, so the first-frame watchdog must own that error.
- `someonejoined` is a real message carrying only a UUID, and a room listing can contain a member with no `streamID`, no label and no publisher flag. Presence parsing must tolerate both.
- Salted-ID math verified against .NET SHA-256, including the `%20` encode case and the `abc` vector.
- The generated answer's video m-line is `m=video 0` with `a=recvonly`; port 0 means reject in RFC 3264. The shipped OBS plugin answers the same way and it survives gathering, so it is probably a browser-accepted trickle placeholder — unverified. If a real publisher ignores the receiver in Task 10, this is the first suspect.
- `disableAutoNegotiation` must be true for the viewer; otherwise libdatachannel answers inside `setRemoteDescription` and the explicit answer throws. The product already sets it at `webrtc_client.cpp:520`.
- No removal event arrived when a room peer left (~6 s). Presence cannot rely on removal messages; verify with a real publisher in Task 10.
- libdatachannel on Windows cannot verify root CAs (pre-existing); TLS still connects. Do not treat this as a receiver regression.

## P0 findings (t12, scene injection)

- Streamlabs 1.22.5 has no obs-websocket (no DLL, zero app.asar hits), and OBS scripting cannot create scenes or sources. Collection JSON is rewritten by Streamlabs while running, so editing it is unsafe.
- Streamlabs exposes an internal JSON-RPC API on `\\.\pipe\slobs` (loopback TCP 127.0.0.1:28194 by default): `ScenesService.createScene`, then `Scene["scene_<id>"].createAndAddSource(name, "spout_capture", {spoutsenders, compositemode: 3})`. It is unversioned and unsupported for this use.
- The bundled 1.22.5 plugin defaults fresh Spout2 sources to `compositemode: 3` (measured on live sources), matching the user's observation.
- Decision: documented manual setup as the baseline, plus an opt-in external helper script with dry-run. No in-app scene mutation in 0.3.0.

---

### Task 0A: SpoutDX probe

**Files:**
- Create: `native-qt/tools/receiver_spikes/spoutdx_probe.cpp`
- Create: `native-qt/tools/receiver_spikes/CMakeLists.txt` (or a `VERSUS_BUILD_RECEIVER_SPIKES` option in `native-qt/CMakeLists.txt`)

**Interfaces:**
- Produces: a probe executable that creates a D3D11 device, fills a straight-alpha test texture, opens `spoutDX` with name `SpoutPutProbe`, sends for 60 s. Not imported by product code.

- [ ] **Step 1: Write the probe** — a 1280×720 `B8G8R8A8_UNORM` texture: central opaque circle, transparent corners, 8-bit alpha gradient ramp on one edge.
- [ ] **Step 2: Build and copy the exe outside `<outside-restricted-tree>`** (for example `<outside-restricted-tree>/spoutdx-probe/`). Run it.
- [ ] **Step 3: Verify in Streamlabs 1.22.5** — add Spout2 Capture, record the composite mode shown for a fresh source *before* changing it, confirm transparency, then test `Default`, `Premultiplied Alpha`, `Converted Premultiplied Alpha (legacy)`, `Opaque`.
- [ ] **Step 4: Record results** in the task output and a Basic Memory note. Pass = Default shows transparent edges with no tuning; fail triggers the SpoutLibrary readback fallback decision.
- [ ] **Step 5: Commit the probe only if it is useful as a diagnostic**; otherwise leave it untracked and say so.

### Task 0B: Decode probes

**Files:**
- Create: `native-qt/tools/receiver_spikes/ffmpeg_decode_probe.cpp`
- Create: `native-qt/tools/receiver_spikes/mf_decode_probe.cpp` [status: the spikes live in `native-qt/tools/receiver_spikes/`, uncommitted probe sources kept out of the product build]

**Interfaces:**
- Produces: two console probes that decode one H.264 file, one HEVC file, one AV1 file to a D3D11 texture and print backend, format, array slice, dimensions, frame count. Throwaway.

- [ ] **Step 1: Repair enough FFmpeg plumbing for a probe** — restore `include/` and import libs from the pinned bundle, define `VERSUS_HAS_FFMPEG`, load `avcodec-62.dll`/friends from `<bin>/ffmpeg` with `LoadLibraryEx`.
- [ ] **Step 2: Write the FFmpeg probe** using `avcodec_find_decoder`, `d3d11va`, `AVD3D11VADeviceContext` on a created `ID3D11Device`.
- [ ] **Step 3: Write the MF probe** using `MFCreateDXGIDeviceManager` and the H.264/HEVC/AV1 decoder MFTs; report whether Store codec packages are required.
- [ ] **Step 4: Run all three codecs on both probes**; record format, slice, frames, init failures.
- [ ] **Step 5: Document** which backend is primary per codec and any packaging need. Commit probe sources only if reusable.

### Task 0C: Handshake and scene-API probes

**Files:**
- Create: `native-qt/tools/receiver_spikes/viewer_probe.cpp`
- Create: `native-qt/tools/receiver_spikes/scene_api_probe.md` (findings; no code unless an API exists)

**Interfaces:**
- Produces: (a) a viewer-only probe that joins a real VDO.Ninja stream, answers the publisher offer, and prints the received video MID and codec without decoding; (b) a written determination of whether Streamlabs 1.22.5 or OBS exposes a supported scene/source creation API.

- [ ] **Step 1: Probe the viewer handshake** using the viewer facts from `.research/0.3-receiver/vdo-protocol.md`: joinroom, listing de-salt, `play`, answer, ICE.
- [ ] **Step 2: Confirm** the offer arrives, the answer is accepted, and the track opens. Record the exact messages.
- [ ] **Step 3: Investigate scene injection** — obs-websocket v5 in OBS, Streamlabs internal API/websocket, scene-collection JSON, and Lua-equivalent scripting. Do not modify a live scene collection.
- [ ] **Step 4: Report** whether a supported path exists; if none, state that manual setup ships and auto-config is deferred.

### Task 1: Worker protocol and supervisor

**Files:**
- Create: `native-qt/include/versus/receiver/worker_protocol.h`
- Create: `native-qt/src/receiver/worker_protocol.cpp`
- Create: `native-qt/include/versus/receiver/receiver_supervisor.h`
- Create: `native-qt/src/receiver/receiver_supervisor.cpp`
- Create: `native-qt/tests/test_worker_protocol.cpp`
- Create: `native-qt/tests/test_receiver_supervisor.cpp`
- Create: `native-qt/tests/fake_receiver_worker.cpp` (test stub executable)
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `versus::receiver::WorkerCommand` / `WorkerEvent` structs; `std::string encodeWorkerCommand(const WorkerCommand&)`, `std::optional<WorkerEvent> decodeWorkerEvent(std::string_view)`; `class ReceiverSupervisor : public QObject` with `int addCard(const ReceiveCardConfig&)`, `void activate(int)`, `void deactivate(int)`, `ReceiveCardState state(int) const`, signals `cardStateChanged(int, ReceiveCardState, QString detail)` and `cardStats(int, WorkerStats)`.
- Consumes: nothing beyond Qt.

- [ ] **Step 1: Write failing tests** for command/event JSON round-trips (start, stop, set_audio, set_buffer; state, stats, error), malformed lines ignored, and supervisor transitions with a fake worker executable: Stopped → Starting → Live, unexpected exit → one restart → Failed, three exits in 60 s latch.
- [ ] **Step 2: Run** `ctest --test-dir native-qt/build -R "WorkerProtocol|ReceiverSupervisor" --output-on-failure`; confirm failure.
- [ ] **Step 3: Implement** the protocol codec and supervisor using `QProcess`, line-buffered stdout parsing, and a `CreateJobObject` with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`. Emit a clear-frame request to the worker on stop; on unexpected exit, invoke a parent-side clear helper (stub in this task, wired in Task 8).
- [ ] **Step 4: Run** the same tests; then the full suite.
- [ ] **Step 5: Commit** `feat(receiver): add worker protocol and supervisor`.

### Task 2: Viewer signalling and URL parsing

**Files:**
- Modify: `native-qt/include/versus/signaling/vdo_signaling.h`
- Modify: `native-qt/src/signaling/vdo_signaling.cpp`
- Create: `native-qt/include/versus/receiver/receive_url.h`
- Create: `native-qt/src/receiver/receive_url.cpp`
- Create: `native-qt/tests/test_receive_signaling.cpp`
- Create: `native-qt/tests/test_receive_url.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `struct ReceiveUrl { std::string streamId, room, password, salt, wss; }`; `std::optional<ReceiveUrl> parseReceiveUrl(std::string_view)`; `std::string desaltStreamId(std::string_view listed, std::string_view password, std::string_view salt)`; `VdoSignaling::requestStream(std::string_view plainStreamId)`, `stopStream()`, callbacks `onRoomVideoAdded/Removed`.
- Consumes: existing `VdoSignaling` hash/decrypt/ICE code.

- [ ] **Step 1: Write failing tests** for URL parsing: `view`, `streamid`, `pull`, `password|pass|pw|p`, `room`, `salt`, `wss`; fragment-over-query overrides; percent-decoding without `+`→space; reject non-VDO hosts, non-http(s), and URLs with no stream/room; 6-hex de-salt; `play` message shape; room add/remove parsing.
- [ ] **Step 2: Run** the two test targets; confirm failure.
- [ ] **Step 3: Implement** the parser and the additive `VdoSignaling` methods; leave the publisher contract unchanged.
- [ ] **Step 4: Run** tests plus full suite.
- [ ] **Step 5: Commit** `feat(receiver): add viewer signalling and URL parsing`.

### Task 3: Packed-alpha handshake

**Files:**
- Create: `native-qt/include/versus/receiver/packed_alpha_protocol.h`
- Create: `native-qt/src/receiver/packed_alpha_protocol.cpp`
- Modify: `native-qt/src/app/versus_app.cpp` (announce once on data-channel open; add meta)
- Create: `native-qt/tests/test_packed_alpha_protocol.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `struct PackedAlphaMeta { int v=1; std::string layout, mask, alpha, zero, carrier; int displayW, displayH, packedW, packedH, fps; std::string codec, srcApp, srcVersion; int bufferHintMs, gen; }`; `std::string encodePackedAlphaSend(std::string_view mid, const PackedAlphaMeta&)`, `std::string encodePackedAlphaAck(std::string_view mid)`, `std::string encodePackedAlphaWithdraw(std::string_view mid)`, `std::optional<PackedAlphaMessage> parsePackedAlpha(std::string_view)`.
- Consumes: sender's current MID and encoder config.

- [ ] **Step 1: Write failing tests** for exact token strings, `alpha_mid` equality, withdraw with empty value, unknown fields ignored, `gen` increment, and that the publisher emits `alpha_send` when packed and still dispatches frames without an ack.
- [ ] **Step 2: Run** the protocol tests; confirm failure.
- [ ] **Step 3: Implement** the codec, wire the publisher announcement, and add the receiver ack/withdraw paths (the receiver side is called from Task 10).
- [ ] **Step 4: Run** protocol tests plus full suite.
- [ ] **Step 5: Commit** `feat(receiver): add packed-sbs-v1 handshake`.

### Task 4: RTP receive pipeline (H.264/H.265)

**Files:**
- Create: `native-qt/include/versus/receiver/rtp_reorder.h`
- Create: `native-qt/src/receiver/rtp_reorder.cpp`
- Create: `native-qt/include/versus/receiver/receive_media_pipeline.h`
- Create: `native-qt/src/receiver/receive_media_pipeline.cpp`
- Create: `native-qt/tests/test_rtp_reorder.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `class RtpReorderBuffer` with `void push(RtpPacket)`, `std::optional<AccessUnit> pop()`, `void setBufferMs(int)`, `std::vector<uint16_t> takeNackSequenceNumbers()`, `void requestKeyframe()`; `class ReceiveMediaPipeline` owning the libdatachannel track callbacks, depacketizer choice, NACK/RTX normalization, and an output queue of access units.
- Consumes: libdatachannel track API.

- [ ] **Step 1: Write failing tests** with synthetic RTP: out-of-order within the buffer, late packet after buffer, marker-bit frame boundary, fragmented loss generating NACKs, RTX original-sequence restoration, and keyframe request on first frame.
- [ ] **Step 2: Run** `ctest -R RtpReorder`; confirm failure.
- [ ] **Step 3: Implement** the reorder buffer and pipeline, using libdatachannel `H264RtpDepacketizer`/`H265RtpDepacketizer` behind the buffer, `RtcpNack`/`RtcpPli` builders, and `Track::requestKeyframe`.
- [ ] **Step 4: Run** tests plus full suite.
- [ ] **Step 5: Commit** `feat(receiver): add RTP reorder and NACK/RTX pipeline`.

### Task 4b: Receiver logging, diagnostics and remote support bundle

**Files:**
- Create: `native-qt/include/versus/receiver/receiver_log.h`
- Create: `native-qt/src/receiver/receiver_log.cpp`
- Create: `native-qt/include/versus/receiver/receiver_diagnostics.h`
- Create: `native-qt/src/receiver/receiver_diagnostics.cpp`
- Create: `native-qt/tests/test_receiver_log.cpp`, `native-qt/tests/test_receiver_diagnostics.cpp`
- Modify: `native-qt/src/app/versus_app.cpp`, `native-qt/src/control/local_control_server.cpp`, `native-qt/CMakeLists.txt`, `docs/local-control-api.md`

**Interfaces:**
- Produces: `struct ReceiverLogConfig { int card; std::string logDir; std::size_t maxBytes = 16u*1024*1024; int maxFiles = 4; }`; `std::shared_ptr<spdlog::logger> makeReceiverLogger(const ReceiverLogConfig&)`; `std::string redactReceiveUrl(std::string_view)`; `struct HardwareReport { std::string gpuVendor, gpuDevice, driverVersion, osBuild, probeError; std::array<bool,3> mfDecoder; std::array<bool,3> ffmpegDecoder; }`; `HardwareReport probeHardware()`; `QJsonObject buildReceiveDiagnostics(const ReceiverSupervisor&, const HardwareReport&)`.
- Consumes: `ReceiverSupervisor` from Task 1; the existing spdlog setup in `main.cpp` and the local-control export/issue-report paths.

- [ ] **Step 1: Write failing tests** for log path naming and rotation config, redaction of passwords/URLs/TURN credentials, the `receive[]` and `hardware` diagnostics shape, `issue_report` including bounded parent and worker log tails, and hardware-probe failure as a named field.
- [ ] **Step 2: Run** `ctest -R "ReceiverLog|ReceiverDiagnostics"`; confirm failure.
- [ ] **Step 3: Implement** the worker logger, hardware probe, diagnostics builder and issue-report/export integration. Follow the existing `%LOCALAPPDATA%\SpoutPut\logs` layout and spdlog format; never add a second logging format.
- [ ] **Step 4: Run** the tests, then the full suite. Wire the worker to its log file through the start command so the parent can report the exact path.
- [ ] **Step 5: Commit** `feat(receiver): add logging and remote diagnostics bundle`.

### Task 5: AV1 depacketizer

**Files:**
- Create: `native-qt/include/versus/receiver/av1_depacketizer.h`
- Create: `native-qt/src/receiver/av1_depacketizer.cpp`
- Create: `native-qt/tests/test_av1_depacketizer.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `class Av1Depacketizer` with `void push(RtpPacket)`, `std::optional<AccessUnit> pop()`; parses the AV1 aggregation header (Z|Y|W|N) and OBU elements, assembles temporal units using Z/Y continuity plus the marker/timestamp/timeout rule, and adds `obu_has_size_field` when the sender cleared it.
- Consumes: RTP payload bytes after the RTP header, plus marker/timestamp metadata.
- Note: AV1 has **no RTP payload descriptor**. The dependency descriptor is an RTP header extension and belongs in Task 4's raw-RTP handler, not the depacketizer; Task 5 assembles from Z/Y and the marker, exactly as WebRTC does.
- Reference (read, do not vendor): WebRTC `third_party/webrtc/modules/rtp_rtcp/source/video_rtp_depacketizer_av1.cc` and its `RtpDepacketizer`/dependency-descriptor handling in the Chromium tree. This is the same stack OBS/Chromium uses for AV1 over WebRTC.

- [ ] **Step 1: Write failing tests** with constructed payloads: single OBU, aggregation header with two OBUs, fragmented OBU across packets, dependency-descriptor present and absent, and a malformed descriptor rejected.
- [ ] **Step 2: Run** `ctest -R Av1Depacketizer`; confirm failure.
- [ ] **Step 3: Implement** the descriptor reader and aggregation; reject malformed input without crashing.
- [ ] **Step 4: Run** tests plus full suite.
- [ ] **Step 5: Commit** `feat(receiver): add AV1 RTP depacketizer`.

### Task 6: Decoder backends

**Files:**
- Create: `native-qt/include/versus/receiver/video_decoder.h`
- Create: `native-qt/src/receiver/ffmpeg_decoder.cpp`
- Create: `native-qt/src/receiver/mf_decoder.cpp`
- Create: `native-qt/src/receiver/decoder_factory.cpp`
- Create: `native-qt/tests/test_decoder_selection.cpp`
- Modify: `native-qt/tools/fetch-ffmpeg-lgpl.ps1`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `struct DecodedFrame { ID3D11Texture2D* texture; int arraySlice; int width, height; DXGI_FORMAT format; int64_t ptsUs; }`; `class VideoDecoder { virtual bool init(ID3D11Device*, VideoCodec, int w, int h); virtual bool decode(const uint8_t*, size_t, int64_t); virtual std::optional<DecodedFrame> take(); }`; `std::unique_ptr<VideoDecoder> makeDecoder(DecoderBackend)` with `Mf` then `Ffmpeg` fallback; no software backend.
- Consumes: `ID3D11Device`, FFmpeg DLLs, MF.
- MF policy: enumerate `MFT_CATEGORY_VIDEO_DECODER` with hardware flags and accept only a D3D11-aware transform that returns a GPU texture. A software MFT is rejected with a named reason; a missing AV1 decoder MFT is not a failure when FFmpeg D3D11VA initializes.
- Reference (read, do not import): Chromium `media/gpu/windows/d3d11_video_decoder.cc`, its D3D11 AV1 accelerator, and `media/gpu/av1_decoder.cc` show the `D3D11_VIDEO_DECODER_PROFILE_AV1_VLD_PROFILE` path and surface selection that OBS/Chromium use for hardware AV1.
- Reference (secondary, read, do not import): OBS 33.0.1 `shared/media-playback/media-playback/decode.c` is the **media-source** path, not Browser Source. OBS Browser Source is CEF/Chromium, so the AV1 WebRTC hardware path to study is the Chromium D3D11 decoder above, not this file. Keep `decode.c` only for the FFmpeg hw-device setup and the `avcodec_find_decoder` software-selection trap.

- [ ] **Step 1: Write failing tests** for codec negotiation, fallback order with fake backends, rejection when both hardware backends fail, P010 vs NV12 selection, `_SRGB` rejection, and rejection of a software-only MF decoder.
- [ ] **Step 2: Run** `ctest -R DecoderSelection`; confirm failure.
- [ ] **Step 3: Implement** the interface, FFmpeg D3D11VA backend, MF backend, and factory. The MF backend enumerates hardware transforms, logs the transform name and fallback reason, and never accepts a software MFT. The send-side AV1/HEVC encoder MFT is not evidence of a decoder MFT.
- [ ] **Step 4: Run** tests; then decode all three codecs on the test machine and record results.
- [ ] **Step 5: Commit** `feat(receiver): add hardware decoder backends`.

### Task 7: SBS unpack shader and reference math

**Files:**
- Create: `native-qt/include/versus/receiver/unpack_reference.h`
- Create: `native-qt/src/receiver/unpack_reference.cpp`
- Create: `native-qt/include/versus/receiver/sbs_unpacker.h`
- Create: `native-qt/src/receiver/sbs_unpacker.cpp`
- Create: `native-qt/tests/test_unpack_reference.cpp`
- Create: `native-qt/tests/test_sbs_unpacker.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `void unpackSbsReference(const uint8_t* src, DXGI_FORMAT, int srcW, int srcH, const UnpackParams&, uint8_t* dstBgra);` and `class SbsUnpacker { bool init(ID3D11Device*); bool dispatch(ID3D11Texture2D* src, DXGI_FORMAT, int srcW, int srcH, ID3D11Texture2D* dst, const UnpackParams&); }`.
- Consumes: decoder output texture.

- [ ] **Step 1: Write failing tests** for the reference math using the spec vectors: `(B,G,R)=(255,96,32)` → `(255,96,33)`; alpha 255→255, 128→128; gain 1.5 on 128→192; lift 0.1 on 25→32; split 0.5; limited-range on/off.
- [ ] **Step 2: Run** `ctest -R UnpackReference`; confirm failure.
- [ ] **Step 3: Implement** the reference and the `cs_5_0` shader (16×8) with NV12/P010/BGRA input paths and BGRA output; assert `! _SRGB`.
- [ ] **Step 4: Run** the GPU parity test against the reference on a small texture; tolerance one code.
- [ ] **Step 5: Commit** `feat(receiver): add SBS unpack compute shader`.

### Task 8: Spout sender and clear frame

**Files:**
- Create: `native-qt/include/versus/receiver/spout_receiver_sender.h`
- Create: `native-qt/src/receiver/spout_receiver_sender.cpp`
- Create: `native-qt/tests/test_spout_receiver_sender.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `class SpoutReceiverSender { bool open(const std::string& name, int w, int h); bool send(ID3D11Texture2D*, int x, int y, int w, int h); void clear(int w, int h); void close(); std::string name() const; }`. No parent-hosted clear sender in 0.3.0.
- Consumes: SpoutDX, `ID3D11Device`.
- Reference: `.research/0.3-receiver/spoutdx-sender-plan.md`. `SendTexture` may block on the consumer access mutex and returns true when the copy was skipped, so send from a dedicated thread and count real frames. After `ReleaseSender()` the name is zeroed; never send again. Compare `GetName()` with the requested name after the first send and fail the card on `_1`.

- [ ] **Step 1: Write failing tests** for name stability, rejecting a `_1` suffix, `clear()` holding all-zero frames for 1000 ms, `close()` releasing the registration, no send after close, and open/close idempotence. Run these from outside `<outside-restricted-tree>`.
- [ ] **Step 2: Run** `ctest -R SpoutReceiverSender`; confirm failure (environment failure is reported as such, not hidden).
- [ ] **Step 3: Implement** the wrapper with SpoutDX `SetSenderName`/`SendTexture`/`ReleaseSender`, a dedicated sender thread, the `GetName()` assertion, and the 1000 ms clear.
- [ ] **Step 4: Run** tests; verify a receiver from `SpoutReceiver.exe` sees the name, no `_1`, and the name disappears after stop.
- [ ] **Step 5: Commit** `feat(receiver): add SpoutDX sender wrapper`.

### Task 9: Audio renderer and capture window

**Files:**
- Create: `native-qt/include/versus/receiver/audio_renderer.h`
- Create: `native-qt/src/receiver/audio_renderer.cpp`
- Create: `native-qt/include/versus/receiver/receiver_audio_window.h`
- Create: `native-qt/src/receiver/receiver_audio_window.cpp`
- Create: `native-qt/tests/test_audio_renderer.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `std::vector<AudioDevice> enumerateRenderDevices()`; `class AudioRenderer { bool open(const std::string& deviceId); void submit(const float*, size_t frames); void setVolume(float); void setMuted(bool); void close(); }`; `class ReceiverAudioWindow` creating the 1×1 `WS_VISIBLE` off-screen window with class `SpoutPutReceiverAudio_<card>`.
- Consumes: WASAPI, Win32.
- Reference: `.research/0.3-receiver/audio-renderer-plan.md`. Put the four files in `versus-receiver-protocol`; add `user32` only (not `mmdevapi`, not a second `audio_format_converter.cpp`). Shared-mode event-driven `Initialize` uses periodicity 0 and duration 0. Mute is in-child zeros. Window is `WS_POPUP|WS_VISIBLE` 1×1 at -32000,-32000, no `WS_EX_TOOLWINDOW`/`WS_CHILD`/`HWND_MESSAGE`, with its own message pump. Use `IAudioClock`/`GetStreamLatency` and `AUDCLNT_STREAMFLAGS_RATEADJUST` for the 40 ms budget and drift trim.

- [ ] **Step 1: Write failing tests** for mute writing zeros, volume scaling, device enumeration shape, and window flags (`WS_VISIBLE`, no `WS_EX_TOOLWINDOW`, no `WS_CHILD`).
- [ ] **Step 2: Run** `ctest -R AudioRenderer`; confirm failure.
- [ ] **Step 3: Implement** the renderer (48 kHz float stereo, `AUTOCONVERTPCM|SRC_DEFAULT_QUALITY`) and the window.
- [ ] **Step 4: Run** tests; then `--test-tone` with Streamlabs Application Audio Capture and record the meter/log evidence.
- [ ] **Step 5: Commit** `feat(receiver): add per-stream audio renderer`.

### Task 10: Worker end-to-end pipeline

**Files:**
- Create: `native-qt/src/receiver/receiver_main.cpp`
- Create: `native-qt/include/versus/receiver/receiver_worker.h`
- Create: `native-qt/src/receiver/receiver_worker.cpp`
- Modify: `native-qt/CMakeLists.txt` (Qt-free `spout-put-receiver` target) [status: shipped as `cmake/receiver/worker.cmake`, not in the shared `CMakeLists.txt`; the receiver links no FFmpeg import libraries and loads the DLLs at runtime instead of defining `VERSUS_HAS_FFMPEG`]
- Create: `native-qt/tests/test_receiver_worker_integration.cpp`

**Interfaces:**
- Consumes: Tasks 2–9 (`VdoSignaling`, `PackedAlphaProtocol`, `ReceiveMediaPipeline`, `Av1Depacketizer`, `VideoDecoder`, `SbsUnpacker`, `SpoutReceiverSender`, `AudioRenderer`, `WorkerProtocol`).
- Produces: worker states and stats; `--test-tone`; `--receive-worker` internal entry.

- [ ] **Step 1: Write a failing integration test** that feeds a recorded H.264 access-unit sequence through decoder → unpack → sender with a fake track source, asserting one frame reaches a stub sender and the clear frame is last, plus a first-frame timeout yielding a named `Failed` state.
- [ ] **Step 2: Run** `ctest -R ReceiverWorker`; confirm failure.
- [ ] **Step 3: Implement** the worker wiring: viewer session, token ack, media pipeline, decode queue, present thread, sender, audio, status events.
- [ ] **Step 4: Run** the integration test and the full suite.
- [ ] **Step 5: Commit** `feat(receiver): add worker pipeline`.

### Task 11: Receive UI, cards, and settings

**Files:**
- Create: `native-qt/include/versus/ui/receive_tab.h`
- Create: `native-qt/src/ui/receive_tab.cpp`
- Create: `native-qt/include/versus/ui/receive_card.h`
- Create: `native-qt/src/ui/receive_card.cpp`
- Create: `native-qt/include/versus/receiver/receive_settings.h`
- Create: `native-qt/src/receiver/receive_settings.cpp`
- Modify: `native-qt/src/ui/main_window.cpp`, `native-qt/include/versus/ui/main_window.h`
- Create: `native-qt/tests/test_receive_ui.cpp`, `native-qt/tests/test_receive_settings.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: `ReceiveTab` with `QTabWidget` insertion; `ReceiveCard` object names `receiveCard<i>`, buttons `receiveCard<i>Activate`, labels `receiveCard<i>Status`; `ReceiveSettingsStore` DPAPI JSON at `receive/card/<i>`; advanced section fields from the spec.
- Consumes: `ReceiverSupervisor`.

- [ ] **Step 1: Write failing QtTest cases** for five card states, Activate/Stop toggling, advanced section persistence id, the nine advanced fields, auto-start default off, buffer `max(global, per-card)` resolution, and settings round-trip per card.
- [ ] **Step 2: Run** `ctest -R "ReceiveUI|ReceiveSettings"`; confirm failure.
- [ ] **Step 3: Implement** the tab and card using `CollapsibleSection`, plus settings storage.
- [ ] **Step 4: Run** tests plus full suite.
- [ ] **Step 5: Commit** `feat(ui): add receive tab and cards`.

### Task 12: CLI, local control, diagnostics, congestion

**Files:**
- Modify: `native-qt/src/main.cpp`
- Modify: `native-qt/src/control/local_control_server.cpp`
- Create: `native-qt/include/versus/receiver/congestion_monitor.h`
- Create: `native-qt/src/receiver/congestion_monitor.cpp`
- Create: `native-qt/tests/test_receive_cli.cpp`, `native-qt/tests/test_congestion_monitor.cpp`
- Modify: `native-qt/tests/test_local_control_server.cpp`
- Modify: `native-qt/CMakeLists.txt`

**Interfaces:**
- Produces: flag parsing for `--receive`, `--receive-label`, `--receive-spout-name`, `--receive-audio-device`, `--receive-buffer-ms`; `/receive` JSON; commands `receive_start`, `receive_stop`, `receive_restart`; `CongestionMonitor` with `void sample(GpuEngineCounters, DecodeStats)`, `CongestionLevel level() const`.
- Consumes: `ReceiverSupervisor`, diagnostics JSON.

- [ ] **Step 1: Write failing tests** for CLI parsing, headless receive start, local-control schema/discovery update, diagnostics `receive[]` shape, and congestion thresholds (whole-GPU counters, not only our workers).
- [ ] **Step 2: Run** `ctest -R "ReceiveCli|Congestion|LocalControl"`; confirm failure.
- [ ] **Step 3: Implement** flags, endpoints, diagnostics fields, and congestion sampling.
- [ ] **Step 4: Run** tests plus full suite.
- [ ] **Step 5: Commit** `feat(receiver): add CLI, local control and congestion diagnostics`.

### Task 13: Setup helper, installer, packaging

**Files:**
- Create: `receiver/streamlabs-scene-helper.ps1` (external, user-run)
- Create: `native-qt/tests/test_scene_helper_commands.cpp` (command generation only) or a script test harness
- Modify: `native-qt/installer.nsi`, `native-qt/CMakeLists.txt`, packaging scripts
- Create: `docs/receiver-setup.md`

**Interfaces:**
- Consumes: P0-D evidence. Streamlabs 1.22.5 has no obs-websocket and no scripting path; it exposes internal JSON-RPC on `\\.\pipe\slobs` (TCP 127.0.0.1:28194 fallback): `ScenesService.createScene`, `Scene["scene_<id>"].createAndAddSource(name, "spout_capture", {spoutsenders, compositemode: 3})`.
- Produces: installer entry for `spout-put-receiver.exe`, FFmpeg DLL staging, firewall rule if needed; optional external helper with dry-run.

- [ ] **Step 1: Write the manual setup doc** — exact Streamlabs 1.22.5 and OBS steps: add Spout2 Capture, pin the sender, leave composite mode Default.
- [ ] **Step 2: Write the external helper** — connect to the pipe, `getScenes`, dry-run by default, create only missing senders, pin `spoutsenders` and `compositemode: 3`, `--apply` to commit. Never edit scene collection files.
- [ ] **Step 3: Test the helper** against a mock JSON-RPC server: dry-run makes no create calls; existing sources are skipped; compositemode is pinned to 3; unknown scene refuses.
- [ ] **Step 4: Build a packaged installer** and verify the worker, DLLs, settings paths, and helper presence.
- [ ] **Step 5: Commit** `feat(receiver): add setup helper and packaging`.

### Task 14: End-to-end, soak, buffer measurement, docs

**Files:**
- Create: `native-qt/e2e/receiver-e2e.js` (or extend the existing packaged e2e runner)
- Create: `docs/receiver-guide.md`
- Modify: `README.md`, `docs/gitbook/...` only where user-facing

- [ ] **Step 1: Run the packaged app** with a real VDO.Ninja publisher and Streamlabs 1.22.5; verify transparency, audio capture, stop-without-ghost, worker kill/restart, and reconnect. Repeat the transparency check in OBS Studio with the installed `win-spout.dll`.
- [ ] **Step 2: Measure** minimum stable buffer for H.264/HEVC/AV1 at 30/60 fps; record late drops and decode time.
- [ ] **Step 3: Soak** 8 cards at 1080p30/60, then the 16 setting; record CPU, GPU, VRAM, drops, A/V drift.
- [ ] **Step 4: Write** user docs, the measured guidance table, and a community test kit (run with logs, reproduce, send one `issue_report`, privacy note); state that AMD/Intel validation is remote and log-driven.
- [ ] **Step 5: Commit** `docs(receiver): add end-to-end validation and guide`.

### Task 15: Fresh-eyes code review and lint gate

**Files:**
- Create: review report under `.research/0.3-receiver/reviews/` (not product code)

**Interfaces:**
- Consumes: all tasks. The reviewer must not have implemented the feature; this is a fresh context on the whole branch.

- [ ] **Step 1: Read** the spec, this plan, and `git diff main...wt/0.3features`.
- [ ] **Step 2: Design pass** — boundaries, ownership, lifecycle, failure and recovery paths, thread safety, logging, and unnecessary complexity. Flag anything a maintainer would struggle to change safely.
- [ ] **Step 3: Conventions pass** — repository conventions, naming, tests, dead code, and comments. Comments must be simple and readable and explain why, not restate the code. Flag over-engineering and stale comments.
- [ ] **Step 4: Run** `native-qt/qa/lint-receiver.ps1` and `ctest --test-dir native-qt/build -E MainWindowTest --output-on-failure`; include the results.
- [ ] **Step 5: Report** each finding as severity, `file:line`, a plain-language problem, and the required fix. Do not rewrite code. The captain triages blockers into repair tasks and re-runs the gate after repairs.

---

## Self-Review

- Spec coverage: UI, CLI, token, audio, SpoutDX, shader, decoder backends, scene helper, packaging, capacity/congestion, and testing all map to tasks 0–14.
- No task writes production code before a failing test; spikes are explicitly throwaway.
- Every task names exact files and interfaces; later tasks reference earlier `Produces` blocks.
- The five Review Focus risks each have a named test in Tasks 2, 6, 7, 8, 9, and 10.
- P0-D found the Streamlabs JSON-RPC surface; Task 13 ships manual setup plus an opt-in external helper, not an in-app one-click.
