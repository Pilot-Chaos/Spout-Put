"""The entry point the PyInstaller spec points at.

There is no console window, ever: ``--windowed`` and ``CREATE_NO_WINDOW`` are used
for this program and for every child it starts, and failures are panels rather than
tracebacks.  The ``__main__`` guard is not decoration -- PyInstaller's one-dir build
re-executes this module to bootstrap, and without the guard that is a fork bomb.

``--self-check`` does everything that needs no window, no camera and no network: it
imports every module, resolves the measurement core, the shader and the LGPL ffmpeg,
reads the OBS profile, and prints what it found.  It exists so the packaged bundle
can be shown to be intact without clicking anything.  It is a gate, not testing.
"""

from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="latency-tool - remote latency for the "
                                             "Game Capture chain")
    ap.add_argument("--self-check", action="store_true",
                    help="print the environment the tool depends on and exit")
    ap.add_argument("--capture-check", type=float, default=0.0, metavar="SECONDS",
                    help="open the camera, capture for SECONDS, decode, and report. "
                         "Writes JSON and text next to the reports folder, because a "
                         "--windowed build has no console to print to")
    ap.add_argument("--device", default="OBS Virtual Camera")
    ap.add_argument("--file", default="",
                    help="use a video file instead of the camera (the offline gate's "
                         "source)")
    ap.add_argument("--smoke-ui", type=int, default=0, metavar="MILLISECONDS",
                    help="build the window, pump it for MILLISECONDS, and exit. A gate: "
                         "nothing is clicked and nothing is measured")
    ap.add_argument("--tool-dir", default="")
    ap.add_argument("--runs-dir", default="")
    ap.add_argument("--game-capture", default="")
    return ap.parse_args(argv)


def _report_line(text: str) -> None:
    """Print when there is somewhere to print, and never raise when there is not."""
    try:
        if sys.stdout is not None:
            print(text)
            sys.stdout.flush()
    except Exception:
        pass


def capture_check(seconds: float, device: str, path: str, runs_dir: str) -> int:
    """The real capture path, from the packaged bundle, without the window.

    This is the gate that matters for a frozen build: it opens the DirectShow device
    through the bundled ffmpeg, reads real frames, runs the two decoder threads, and
    writes what happened.  It is a gate and not testing -- nothing here is a
    measurement of anything, and the decoder's verdicts are reported as they are.
    """
    import json
    import time

    import capture_service as cs

    try:
        source = (cs.file_source(path, realtime=False) if path
                  else cs.dshow_source(device))
    except Exception as exc:
        _report_line(f"capture-check: could not build the source: "
                     f"{type(exc).__name__}: {exc}")
        return 2
    _report_line(f"capture-check source: {source.label}")
    _report_line("capture-check command: " + " ".join(getattr(source, "command", [])))
    service = cs.CaptureService()
    try:
        service.open(source)
    except Exception as exc:
        _report_line(f"capture-check: could not open: {type(exc).__name__}: {exc}")
        return 2
    geometry = service.probe_geometry(timeout_s=10.0)
    _report_line(f"capture-check geometry: {geometry.name} frame {geometry.frame_size} "
                 f"left {geometry.ref_xy} right {geometry.recv_xy}")
    side = service.capture_session(seconds, mode="partner")
    service.close()
    summary = {
        "source": source.label,
        "command": getattr(source, "command", None),
        "seconds": seconds,
        "geometry": geometry.to_dict(),
        "static_warning": service.static_warning or None,
        "frames_read": side.frames_read,
        "frames_null": side.frames_null,
        "samples": len(side.samples),
        "rejected": side.rejected,
        "reject_reasons": side.reject_reasons,
        "frames_dropped_by_decoder": side.frames_dropped_by_decoder,
        "geometry_detail": geometry.detail,
    }
    os.makedirs(runs_dir, exist_ok=True)
    tag = time.strftime("%Y%m%d-%H%M%S")
    out = os.path.join(runs_dir, f"capture-check-{tag}.json")
    with open(out, "w", encoding="utf-8") as fh:
        json.dump(summary, fh, indent=2)
        fh.write("\n")
    _report_line("capture-check: " + json.dumps(summary, indent=2))
    _report_line(f"capture-check wrote {out}")
    return 0 if side.frames_read else 1


def smoke_ui(milliseconds: int, tool_dir: str, runs_dir: str, exe: str) -> int:
    """Construct the window, pump the event loop, and exit.  A gate over the widgets."""
    import time
    import tkinter as tk

    import ui

    root = tk.Tk()
    root.withdraw()
    app = ui.App(root, tool_dir, runs_dir, exe)
    deadline = time.perf_counter() + milliseconds / 1000.0
    while time.perf_counter() < deadline:
        root.update()
        time.sleep(0.02)
    # Exercise the panels that need no camera and no network: the checklist and the
    # trust line are both already built by App.__init__.
    lines = [
        f"ui: window built with {len(app.rail)} rail buttons",
        f"ui: camera list {list(app.device_box.cget('values'))[:4]}",
        f"ui: status {app.status.get()[:120]}",
        f"ui: checklist {len(app.result_text.get('1.0', 'end'))} characters",
        f"ui: trust line {len(app.trust.cget('text'))} characters",
    ]
    for line in lines:
        _report_line(line)
    if sys.stdout is None:
        os.makedirs(runs_dir, exist_ok=True)
        with open(os.path.join(runs_dir, "smoke-ui-last.txt"), "w",
                  encoding="utf-8") as fh:
            fh.write("\n".join(lines) + "\n")
    app.on_close()
    return 0


def self_check() -> int:
    import bootstrap

    print("latency-tool self-check")
    print("=" * 60)
    print(f"frozen: {getattr(sys, 'frozen', False)}")
    print(f"executable: {sys.executable}")
    print(f"python: {sys.version.split()[0]}")
    probe = bootstrap.install()
    print(f"measurement core (latency_probe) at: {probe or '(already importable)'}")

    import capture_service as cs
    import obs_scene
    import remote
    import session as sess
    import ui
    from latency_probe import protocol

    print(f"pattern version: {protocol.PROTOCOL_VERSION}  tool version: {sess.TOOL_VERSION}")
    print(f"decoder: protocol.decode, block {protocol.BLOCK_W}x{protocol.BLOCK_H}, "
          f"{protocol.GRID_COLS}x{protocol.GRID_ROWS} cells")
    try:
        print(f"LGPL ffmpeg: {cs.resolve_ffmpeg()}")
    except cs.CaptureServiceError as exc:
        print(f"LGPL ffmpeg: MISSING - {exc}")
    try:
        print(f"shader: {obs_scene.resolve_shader()}")
    except obs_scene.SceneError as exc:
        print(f"shader: MISSING - {exc}")
    profile = obs_scene.read_profile()
    print(f"OBS scenes folder: {obs_scene.scenes_dir()} "
          f"(exists: {os.path.isdir(obs_scene.scenes_dir())})")
    print(f"OBS base canvas: {profile.base_cx}x{profile.base_cy} "
          f"(output {profile.output_cx}x{profile.output_cy}), active collection "
          f"{profile.active_collection!r}")
    print(f"OBS Spout2 plugin: {obs_scene.shader_plugin_dir()} "
          f"(exists: {os.path.isdir(obs_scene.shader_plugin_dir())})")
    tool_dir = os.path.abspath(ui.default_tool_dir())
    print(f"tool folder: {tool_dir}")
    print(f"tool folder is inside the product repository: "
          f"{ui.inside_workspace_tree(tool_dir)}"
          + ("  <-- Spout's registry write is denied from here (err=5)"
             if ui.inside_workspace_tree(tool_dir) else ""))
    print(f"reports folder: {ui.default_runs_dir()}")
    print("game-capture.exe guess: "
          + (ui.default_app_path() or "(not found; set it in the window)"))
    print("offsets: partner - host. L(partner->host) = delta_host + offset; "
          "L(host->partner) = delta_partner - offset")
    print("self-check only: no window was opened, no camera was opened, no network was "
          "used, and nothing was measured.")
    return 0


def main(argv=None) -> int:
    args = parse_args(argv)
    # Before anything that imports the measurement core: from source, that package is
    # not installed anywhere and this is what puts it on sys.path.
    import bootstrap
    bootstrap.install()
    import ui

    tool_dir = os.path.abspath(args.tool_dir or ui.default_tool_dir())
    runs_dir = os.path.abspath(args.runs_dir or ui.default_runs_dir())
    exe = args.game_capture or ui.default_app_path()
    if args.self_check:
        return self_check()
    if args.capture_check > 0:
        return capture_check(args.capture_check, args.device, args.file, runs_dir)
    if args.smoke_ui > 0:
        return smoke_ui(args.smoke_ui, tool_dir, runs_dir, exe)
    return ui.main(["--tool-dir", tool_dir, "--runs-dir", runs_dir,
                    "--game-capture", exe])


if __name__ == "__main__":
    raise SystemExit(main())
