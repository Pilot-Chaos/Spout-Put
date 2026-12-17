# native-qt/qa — QA helper scripts

## cleanup-spout-tests.ps1

Run this **before the build and before `ctest`** — not only after a failure:

- build reports `LNK1104: cannot open file '...\bin\test_spout_capture.exe'`
- build reports `Error removing directory .../build/bin/ffmpeg`
- the Spout tests flake, segfault, or `ctest` says `[resource busy or locked]`

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/cleanup-spout-tests.ps1          # stop leaks
powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/cleanup-spout-tests.ps1 -DryRun  # show, do not stop
```

Why: a crashed or interrupted test leaves one of these images running —

- `test_spout_capture.exe`
- `test_spout_receiver_sender.exe` (registers real SpoutDX senders, one per slot)
- `spout_test_sender.exe`
- `ffmpeg_encoder_stall_helper.exe`
- `ffmpeg_probe_hang_helper.exe`

A leaked test binary holds a Spout sender (or its access mutex), so the next run
fails or segfaults, and keeps its own image open so the next link cannot replace
it. A leaked FFmpeg helper keeps `build/bin` busy, so the app build's post-build
staging of `build/bin/ffmpeg` fails with "Error removing directory". Cleanup is
needed on success too: passing `SpoutCaptureTest` runs have left fresh
`test_spout_capture.exe` instances behind.

The script only ever considers those five image names, never `spout-put.exe` or
any other process, never a process whose executable is outside the invoking
worktree root (another worktree's CTest may be using the same test image name),
and never touches its own PID or any ancestor. It prints each PID and path before
stopping it, waits up to `-TimeoutSeconds` (default 5) for the exit, and exits 0
only when no target process is left. Pass `-WorktreeRoot` to scope it elsewhere.

If `ctest` still reports `[resource busy or locked]` right after a crash, wait a
couple of seconds and run the script again: a dying process can hold the image
briefly.

Do not wire it into CTest yet; stop leaks before invoking the build and the suite.

## lint-receiver.ps1

Advisory clang-tidy gate for the native receiver. It runs the LLVM bundled with
Visual Studio 18 (no separate LLVM install is needed) through `native-qt/tools/vs18-env.cmd`,
because the compile database's entries invoke `cl.exe` and the MSVC/vcpkg Qt
include trees only resolve inside that environment.

Coverage is **every `.cpp` under `native-qt/src/receiver/`**, discovered by glob
rather than from a list, so a new receiver source is linted as soon as it exists,
plus four receiver sources the glob cannot reach because they live elsewhere:

- `src/diagnostics/support_bundle.cpp` — receiver code under `src/diagnostics/`.
- `src/signaling/vdo_signaling.cpp` — the signalling source the worker drives for
  the viewer role. It sat outside the gate until a review noticed nothing linted it.
- `src/ui/receive_card.cpp` and `src/ui/receive_tab.cpp` — receiver UI sources owned
  by `cmake/receiver/render_ui.cmake`.

Today that is every one of the 25 `.cpp` files under `src/receiver/` (audio_renderer,
av1_depacketizer, congestion_monitor, decoder_factory, ffmpeg_decoder, mf_decoder,
opus_decoder, packed_alpha_protocol, receive_media_pipeline, receive_settings,
receive_url, receiver_audio_window, receiver_diagnostics, receiver_log, receiver_main,
receiver_supervisor, receiver_worker, rtp_reorder, sbs_unpacker, scene_setup_client,
scene_setup_settings, spout_receiver_sender, unpack_reference, viewer_session,
worker_protocol) plus the four sources above — 29 files.
The list is not maintained here; the glob is the list, so this paragraph only has to say
what the glob covers.

`vdo_signaling.cpp` is compiled by several targets, and the lifecycle test's
compile-database entry puts `native-qt/tests/signaling_lifecycle` first on the
include path, where a hand-written `rtc/rtc.hpp` stub lives. clang-tidy can pick
that entry, the stub raises a `clang-diagnostic-error`, and the whole run fails as
"could not analyse". The script therefore lints against a filtered copy of the
compile database (temp directory, build tree untouched) with the stub entries
removed, so the real headers win.

Warning baseline: **`Total: 0 warning(s)`** across 29 sources (exit 0; findings are
advisory, not a pass/fail gate). The run prints `Total: N warning(s)` on stdout; the gate's exit
code is about whether clang-tidy ran, not about the count. Any reported warning is new, because
the baseline is clean.

The rules live in `native-qt/.clang-tidy`: `bugprone-*` and `performance-*` with
the noisy checks removed, a readability subset, `WarningsAsErrors` empty, and
diagnostics filtered to `versus/` headers so vendored dependencies do not drown
the receiver. Nothing here reformats a file.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/lint-receiver.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/lint-receiver.ps1 -OutFile lint-baseline.log
powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/lint-receiver.ps1 -Sources src/receiver/rtp_reorder.cpp
```

Exit 0 means clang-tidy ran on every source — findings are reported but advisory.
Exit 2 means `native-qt/build/compile_commands.json` is missing; the script prints
the exact configure command with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` instead of
guessing. Exit 1 means a source is missing or is not in that database: reconfigure
and re-run. The report goes to stdout, plus `-OutFile` when given.

## lock-run.ps1

Use this around `cmake --build` and `ctest` when more than one agent task is
working in the same worktree. It takes a per-worktree named mutex derived from the
resolved worktree root's SHA-256: `build`, `ctest`, and `ffmpeg` share
`Global\SpoutPutReceiver-<root-hash>-buildtest`; `lint` uses
`Global\SpoutPutReceiver-<root-hash>-lint`, where `<root-hash>` is the first 16 hex
characters of the hash. Independent worktrees can therefore build and test in
parallel, while two Ninja or CTest processes in the same worktree do not race over
`native-qt/build`; the waiter times out after 45 minutes.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/lock-run.ps1 `
  -Name build -Command "native-qt\tools\vs18-env.cmd cmake --build native-qt/build --target test_rtp_reorder"

powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/lock-run.ps1 `
  -Name ctest -Command "native-qt\tools\vs18-env.cmd ctest --test-dir native-qt/build -R RtpReorder --output-on-failure"
```

Run the cleanup helper outside the lock, before the build or suite.

The command is handed to `cmd /c`, so PowerShell 5.1 escapes it as a native argument
and embedded double quotes are not preserved reliably. Keep `-Command` to a simple
command line: no nested quotes, and prefer a script file or a path without spaces when a
quoted argument is unavoidable. `-Name` accepts `build`, `ctest`, `lint` and `ffmpeg`
(the last shares the `buildtest` lock, because an FFmpeg probe writes the same tree).

The wrapper also points `TMP`/`TEMP` at a workspace-local temp directory (`untracked/tmp`,
gitignored) before spawning, because some sandboxed environments deny child processes writes
under the process `%TEMP%`.

## Expected log noise under the sandbox

A receiver worker writes its log to `%LOCALAPPDATA%\SpoutPut\logs\receiver\`. That path
is outside the writable workspace, so the sandbox refuses it and the worker prints one
line per run:

```text
worker: cannot open log C:\Users\<user>\AppData\Local\SpoutPut\logs\receiver\card-0-<uuid>.log: <reason>
```

This is expected, not a failure. `makeReceiverLogger` cannot return a null logger any
more: a failed open yields a logger with no sinks, so every subsequent log line is
discarded and the worker keeps running. The line exists so a real permission
problem is visible instead of silent. Inside a normal desktop session the same path is
writable and the file is created.
