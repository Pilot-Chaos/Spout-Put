# native-qt/qa — QA helper scripts

## cleanup-spout-tests.ps1

Run this **before the build and before `ctest`** — not only after a failure:

- build reports `LNK1104: cannot open file '...\bin\test_spout_capture.exe'`
- build reports `Error removing directory .../build/bin/ffmpeg`
- the Spout tests flake, segfault, or `ctest` says `[resource busy or locked]`

```powershell
pwsh -File native-qt/qa/cleanup-spout-tests.ps1          # stop leaks
pwsh -File native-qt/qa/cleanup-spout-tests.ps1 -DryRun  # show, do not stop
```

Why: a crashed or interrupted test leaves one of these images running —

- `test_spout_capture.exe`
- `spout_test_sender.exe`
- `ffmpeg_encoder_stall_helper.exe`
- `ffmpeg_probe_hang_helper.exe`

A leaked test binary holds a Spout sender (or its access mutex), so the next run
fails or segfaults, and keeps its own image open so the next link cannot replace
it. A leaked FFmpeg helper keeps `build/bin` busy, so the app build's post-build
staging of `build/bin/ffmpeg` fails with "Error removing directory". Cleanup is
needed on success too: passing `SpoutCaptureTest` runs have left fresh
`test_spout_capture.exe` instances behind.

The script only ever considers those four image names, never `spout-put.exe` or
any other process, and never touches its own PID or any ancestor. It prints each
PID and path before stopping it, waits up to `-TimeoutSeconds` (default 5) for the
exit, and exits 0 only when no target process is left.

If `ctest` still reports `[resource busy or locked]` right after a crash, wait a
couple of seconds and run the script again: a dying process can hold the image
briefly.

Do not wire it into CTest yet; stop leaks before invoking the build and the suite.

## lint-receiver.ps1

Advisory clang-tidy gate for the native receiver. It runs the LLVM bundled with
Visual Studio 18 (nothing is installed) through `native-qt/tools/vs18-env.cmd`,
because the compile database's entries invoke `cl.exe` and the MSVC/vcpkg Qt
include trees only resolve inside that environment.

Coverage is **every `.cpp` under `native-qt/src/receiver/`**, discovered by glob
rather than from a list, so a new receiver source is linted as soon as it exists,
plus two sources the glob cannot reach because they are receiver code living
elsewhere:

- `src/diagnostics/support_bundle.cpp` — receiver code under `src/diagnostics/`.
- `src/signaling/vdo_signaling.cpp` — the signalling source the worker drives for
  the viewer role. It sat outside the gate until t52 noticed nothing linted it.

Today that is:

- `packed_alpha_protocol.cpp`
- `receive_media_pipeline.cpp`
- `receive_url.cpp`
- `receiver_diagnostics.cpp`
- `receiver_log.cpp`
- `receiver_main.cpp`
- `receiver_supervisor.cpp`
- `rtp_reorder.cpp`
- `worker_protocol.cpp`
- `src/diagnostics/support_bundle.cpp`
- `src/signaling/vdo_signaling.cpp`

`vdo_signaling.cpp` is compiled by several targets, and the lifecycle test's
compile-database entry puts `native-qt/tests/signaling_lifecycle` first on the
include path, where a hand-written `rtc/rtc.hpp` stub lives. clang-tidy can pick
that entry, the stub raises a `clang-diagnostic-error`, and the whole run fails as
"could not analyse". The script therefore lints against a filtered copy of the
compile database (temp directory, build tree untouched) with the stub entries
removed, so the real headers win. Baseline for that source is **0 findings**
(164 generated warnings, all in non-user code or suppressed); the receiver sources
are 0 as well.

The rules live in `native-qt/.clang-tidy`: `bugprone-*` and `performance-*` with
the noisy checks removed, a readability subset, `WarningsAsErrors` empty, and
diagnostics filtered to `versus/` headers so vendored dependencies do not drown
the receiver. Nothing here reformats a file.

```powershell
pwsh -File native-qt/qa/lint-receiver.ps1
pwsh -File native-qt/qa/lint-receiver.ps1 -OutFile .research/0.3-receiver/lint-baseline.log
pwsh -File native-qt/qa/lint-receiver.ps1 -Sources src/receiver/rtp_reorder.cpp
```

Exit 0 means clang-tidy ran on every source — findings are reported but advisory.
Exit 2 means `native-qt/build/compile_commands.json` is missing; the script prints
the exact configure command with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` instead of
guessing. Exit 1 means a source is missing or is not in that database: reconfigure
and re-run. The report goes to stdout, plus `-OutFile` when given.

## lock-run.ps1

Use this around `cmake --build` and `ctest` when more than one agent task is
working in the same worktree. It takes a per-machine named mutex (`build`,
`ctest`, or `lint`) so two Ninja or CTest processes do not race over
`native-qt/build`; the waiter times out after 45 minutes.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/lock-run.ps1 `
  -Name build -Command "native-qt\tools\vs18-env.cmd cmake --build native-qt/build --target test_rtp_reorder"

powershell -NoProfile -ExecutionPolicy Bypass -File native-qt/qa/lock-run.ps1 `
  -Name ctest -Command "native-qt\tools\vs18-env.cmd ctest --test-dir native-qt/build -R RtpReorder --output-on-failure"
```

Run the cleanup helper outside the lock, before the build or suite.
