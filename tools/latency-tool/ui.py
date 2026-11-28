"""The window: wizard rail, three controls stacked above the preview, and the result.

Layout rules from the design and the owner's review, in the order they are stacked:

1. **Start Spout sender** -- the tool publishes the pattern itself.  The user is
   never asked to run anything from a terminal.
2. **Start Game Capture** -- launches the application with the environment its
   logging needs, configured and instrumented, so it is not set up by hand.
3. **The virtual-camera preview**, with two decoder badges: ``LEFT: your pattern``
   and ``RIGHT: partner's``.  The preview shares the one capture instance with the
   measurement, so a badge is a decoder's verdict on the frames the measurement will
   use, not on a separate preview stream.

Everything that talks to the network or to a device runs on a worker thread.  The
window only ever reads state that a worker has already published, so a slow
handshake or a slow decode cannot freeze the UI.
"""

from __future__ import annotations

import hashlib
import json
import os
import queue
import secrets
import subprocess
import sys
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk
from typing import Callable, Dict, List, Optional

import numpy as np

import bootstrap  # noqa: F401

from latency_probe import protocol
from latency_probe import capture as probe_capture
from latency_probe.sender import Publisher, SpoutSink, SenderError, publish_loop

import capture_service as cs
import obs_scene
import remote
import session as sess
from session import RemoteSample, SideSamples, SessionPayload, TOOL_VERSION

RUN_SECONDS_DEFAULT = 20.0
RAMP_HZ = 240.0
FPS = 240.0
CANVAS = (1920, 1080)
PREVIEW_HZ = 10.0
BADGE_HZ = 1.0
PAIR_TIMEOUT_S = 180.0  # the owner's three-minute pairing timeout
WINDOW_TITLE = "latency-tool - remote latency for the Game Capture chain"


def sha256_of(path: str) -> str:
    try:
        digest = hashlib.sha256()
        with open(path, "rb") as fh:
            for block in iter(lambda: fh.read(1 << 20), b""):
                digest.update(block)
        return digest.hexdigest()
    except OSError:
        return ""


def inside_workspace_tree(path: str) -> bool:
    """Whether this folder sits inside the product repository.

    Load-bearing, not cosmetic: the tree carries a Low mandatory label and Spout's
    sender registry write is denied from a process started inside it (F165), so a
    tool running here shows `OpenFileMapping(ALL)` err=5 instead of a picture.
    """
    node = os.path.abspath(path)
    for _ in range(8):
        if os.path.isdir(os.path.join(node, ".git")) and \
                os.path.isfile(os.path.join(node, "AGENTS.md")):
            return True
        parent = os.path.dirname(node)
        if parent == node:
            break
        node = parent
    return False


def default_tool_dir() -> str:
    if getattr(sys, "frozen", False):
        return os.path.dirname(os.path.abspath(sys.executable))
    return os.path.dirname(os.path.abspath(__file__))


def default_runs_dir() -> str:
    for candidate in (os.path.join(os.environ.get("USERPROFILE", ""), "Documents",
                                   "LatencyTool", "runs"),
                      os.path.join(default_tool_dir(), "runs")):
        if not candidate:
            continue
        try:
            os.makedirs(candidate, exist_ok=True)
            probe = os.path.join(candidate, ".write-probe")
            with open(probe, "w", encoding="utf-8") as fh:
                fh.write("ok")
            os.remove(probe)
            return candidate
        except OSError:
            continue
    return default_tool_dir()


def make_vdo_names() -> Dict[str, str]:
    """Three names for one session, none of them derivable from the clock.

    ``strftime("%m%d%H%M")`` alone made every name predictable to anyone who knew
    roughly when a session started, and the password was the same string as the room
    and the stream.  A random suffix per name removes both: the minute is now only a
    label, and the three names are distinct from each other.
    """
    stamp = time.strftime("%m%d%H%M")
    room = f"latencytool{stamp}{secrets.token_hex(4)}"
    stream = f"latencytool{stamp}{secrets.token_hex(4)}"
    password = f"latencytool{stamp}{secrets.token_hex(4)}"
    return {"room": room, "stream": stream,
            "view_url": f"https://vdo.ninja/?view={stream}&room={room}&solo"
                        f"&password={password}",
            "password": password}


# --- the publisher ----------------------------------------------------------

class PatternPublisher:
    """Publishes the pattern over Spout on its own thread, from the tool's folder.

    Reuses ``latency_probe.sender.SpoutSink`` and ``publish_loop`` unchanged: the
    pattern, its counter and the ramp are the probe's, so whatever the OBS Spout
    source and Game Capture receive is the same picture the measurement decodes.
    """

    def __init__(self):
        self._thread: Optional[threading.Thread] = None
        self._stop = threading.Event()
        self.sink = None
        self.error = ""
        self.label = ""
        self.stats: Dict[str, object] = {}
        self.started_utc_ms = 0

    @property
    def running(self) -> bool:
        return self._thread is not None and self._thread.is_alive()

    def start(self, name: str, canvas: tuple = CANVAS, fps: float = FPS,
              ramp_hz: float = RAMP_HZ, block_at: tuple = (0, 0)) -> None:
        if self.running:
            return
        self.error = ""
        self._stop.clear()
        self.started_utc_ms = int(time.time() * 1000)

        def run() -> None:
            try:
                self.sink = SpoutSink(name, canvas[0] * 2, canvas[1])
            except SenderError as exc:
                self.error = str(exc)
                return
            except Exception as exc:  # pragma: no cover - host dependent
                self.error = f"{type(exc).__name__}: {exc}"
                return
            publisher = Publisher(name=name, fps=fps, ramp_hz=ramp_hz,
                                  canvas_w=canvas[0], canvas_h=canvas[1],
                                  block_at=block_at)
            self.label = (f"publishing as {name!r} at {canvas[0]}x{canvas[1]} "
                          f"(wire {canvas[0] * 2}x{canvas[1]}), {fps:.0f} fps target, "
                          f"{ramp_hz:.0f} Hz ramp")
            try:
                # A long run: the sender stops when the user presses Stop or the
                # window closes, and the loop is the probe's own.
                stats = publish_loop(publisher, 24 * 3600.0, self._guarded_send)
                self.stats = stats.summary()
            except Exception as exc:
                self.error = f"{type(exc).__name__}: {exc}"
            finally:
                if self.sink is not None:
                    try:
                        self.sink.close()
                    except Exception:
                        pass

        self._thread = threading.Thread(target=run, name="spout-publisher", daemon=True)
        self._thread.start()

    def _guarded_send(self, frame) -> None:
        if self._stop.is_set():
            raise SenderError("stopping")
        self.sink(frame)

    def stop(self) -> None:
        self._stop.set()
        thread, self._thread = self._thread, None
        if thread is not None:
            thread.join(timeout=3.0)


# --- the application launcher ----------------------------------------------

class GameCaptureProcess:
    """Launches Game Capture with the environment its logging needs.

    The knowledge encoded here was learned by running the application on this
    machine, not read from its documentation:

    * ``GAME_CAPTURE_PIPELINE_DIAG=1`` enables the ``[PipelineDiag]`` window every
      5 s (``native-qt/src/main.cpp`` reads it through ``versus::diag::enabled()``);
    * **``GAME_CAPTURE_RTC_LOG`` is removed from the child environment.**  Any value
      at all enables verbose libdatachannel logging (``main.cpp:490-508``), and one
      session written that way produced a **74 MB** log; ``0`` does not disable it,
      only an unset or empty variable does;
    * ``VERSUS_FRAME_TRACE`` points at a **fresh path per run**, because the trace
      file is truncated on open (``native-qt/include/versus/app/frame_trace.h``) and
      a reused path destroys the previous run's evidence.
    """

    def __init__(self):
        self._proc: Optional[subprocess.Popen] = None
        self._drain: Optional[threading.Thread] = None
        self.command: List[str] = []
        self.log_path = ""
        self.trace_path = ""
        self.started_utc_ms = 0
        self.error = ""

    @property
    def running(self) -> bool:
        return self._proc is not None and self._proc.poll() is None

    def start(self, exe: str, room: str, stream: str, password: str,
              sender: str, seconds: float, runs_dir: str,
              width: int = 1920, height: int = 1080, fps: int = 60,
              bitrate_kbps: int = 12000, tag: str = "") -> None:
        self.error = ""
        if not os.path.isfile(exe):
            self.error = f"no application at {exe!r}. Set the path to game-capture.exe."
            return
        tag = tag or time.strftime("%Y%m%d-%H%M%S")
        os.makedirs(runs_dir, exist_ok=True)
        self.trace_path = os.path.join(runs_dir, f"frame-trace-{tag}.csv")
        self.log_path = os.path.join(runs_dir, f"game-capture-stdout-{tag}.log")
        flags = [
            "--headless",
            "--source=spout",
            f"--spout-sender={sender}",
            "--alpha-packing=side-by-side-horizontal",
            f"--room={room}",
            f"--stream={stream}",
            f"--password={password}",
            f"--resolution={width}x{height}",
            f"--fps={fps}",
            f"--bitrate-kbps={bitrate_kbps}",
            f"--duration-ms={int(max(30.0, seconds + 180.0) * 1000)}",
        ]
        env = dict(os.environ)
        env["GAME_CAPTURE_PIPELINE_DIAG"] = "1"
        env.pop("GAME_CAPTURE_RTC_LOG", None)  # any value enables a 74 MB log
        env["VERSUS_FRAME_TRACE"] = self.trace_path
        env.setdefault("GAME_CAPTURE_SPOUT_SENDER", sender)
        self.command = [exe, *flags]
        creation = 0x08000000 if os.name == "nt" else 0  # no console window, ever
        self._proc = subprocess.Popen(
            self.command, env=env, cwd=os.path.dirname(os.path.abspath(exe)),
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            stdin=subprocess.DEVNULL, creationflags=creation)
        self.started_utc_ms = int(time.time() * 1000)

        def drain() -> None:
            assert self._proc is not None and self._proc.stdout is not None
            # The app adds a stdout sink in headless mode, so this pipe fills fast;
            # nothing reads it otherwise and the child would block on a full pipe.
            with open(self.log_path, "w", encoding="utf-8", errors="replace") as fh:
                for raw in self._proc.stdout:
                    fh.write(raw.decode("utf-8", "replace"))

        self._drain = threading.Thread(target=drain, name="app-stdout", daemon=True)
        self._drain.start()

    def stop(self) -> None:
        proc, self._proc = self._proc, None
        if proc is None:
            return
        for step in (proc.terminate, proc.kill):
            try:
                step()
            except Exception:
                pass
            try:
                proc.wait(timeout=2.0)
                break
            except Exception:
                continue


# --- the window -------------------------------------------------------------

class App:
    def __init__(self, root: tk.Tk, tool_dir: str, runs_dir: str, exe: str = ""):
        self.root = root
        self.tool_dir = tool_dir
        self.runs_dir = runs_dir
        self.publisher = PatternPublisher()
        self.app = GameCaptureProcess()
        self.service = cs.CaptureService()
        self.events: "queue.Queue[tuple]" = queue.Queue()
        self.role = tk.StringVar(value="host")
        self.device = tk.StringVar(value="OBS Virtual Camera")
        self.exe_path = tk.StringVar(value=exe or default_app_path())
        self.names = make_vdo_names()
        self.status = tk.StringVar(value="Ready.")
        self.badges = tk.StringVar(
            value="LEFT: your pattern - not decoding\nRIGHT: partner's - not decoding")
        self.geometry_text = tk.StringVar(value="geometry: not probed yet")
        self.offset: Optional[remote.OffsetView] = None
        self.offset_after: Optional[remote.OffsetView] = None
        self.own_side: Optional[SideSamples] = None
        self.partner_side: Optional[SideSamples] = None
        self.report: Optional[remote.RunReport] = None
        self.partner_payload: Optional[SessionPayload] = None
        self.payload: Optional[SessionPayload] = None
        self.channel = None
        self._preview_photo = None
        self._last_preview = 0.0
        self._last_badge = 0.0
        self._busy = ""
        self._stop_run = threading.Event()
        self._build()
        self.root.after(100, self._pump)
        self._checkup()

    # -- layout --------------------------------------------------------------

    def _build(self) -> None:
        self.root.title(WINDOW_TITLE)
        self.root.geometry("1180x780")
        style = ttk.Style(self.root)
        try:
            style.theme_use("vista")
        except tk.TclError:
            pass
        style.configure("Step.TButton", padding=(8, 4))
        style.configure("Go.TButton", padding=(10, 6))

        outer = ttk.Frame(self.root, padding=8)
        outer.pack(fill="both", expand=True)
        left = ttk.Frame(outer)
        left.pack(side="left", fill="y", padx=(0, 8))
        right = ttk.Frame(outer)
        right.pack(side="left", fill="both", expand=True)

        self._build_rail(left)
        self._build_main(right)

    def _build_rail(self, parent: ttk.Frame) -> None:
        ttk.Label(parent, text="latency-tool", font=("Segoe UI", 14, "bold")).pack(
            anchor="w")
        ttk.Label(parent, text=TOOL_VERSION, foreground="#666").pack(anchor="w")
        box = ttk.LabelFrame(parent, text="This machine is", padding=6)
        box.pack(fill="x", pady=6)
        ttk.Radiobutton(box, text="the host (I invite)", value="host",
                        variable=self.role, command=self._on_role).pack(anchor="w")
        ttk.Radiobutton(box, text="the guest (I join)", value="partner",
                        variable=self.role, command=self._on_role).pack(anchor="w")

        steps = ttk.LabelFrame(parent, text="Steps", padding=6)
        steps.pack(fill="both", expand=True, pady=6)

        self.rail = {}
        order = [
            ("checkup", "1. Start / check this machine", self._checkup),
            ("scene", "2. Prepare the OBS scene collection", self._prepare_scene),
            ("pair", "3. Create invite", self._create_invite),
            ("join", "3. Join with a code", self._join),
            ("offset", "4. Measure the clocks", self._measure_offset),
            ("arm", "5. Arm", self._arm),
            ("run", "6. Start run", self._start_run),
            ("export", "7. Export the report", self._export),
        ]
        for key, label, fn in order:
            button = ttk.Button(steps, text=label, style="Step.TButton",
                                command=fn, width=34)
            button.pack(fill="x", pady=1)
            self.rail[key] = button
        ttk.Button(steps, text="Copy invite text", command=self._copy_invite).pack(
            fill="x", pady=1)
        ttk.Button(steps, text="Paste invite text", command=self._paste_invite).pack(
            fill="x", pady=1)
        ttk.Button(steps, text="Copy samples text", command=self._copy_samples).pack(
            fill="x", pady=1)
        ttk.Button(steps, text="Paste partner's samples",
                   command=self._paste_samples).pack(fill="x", pady=1)
        ttk.Button(steps, text="Re-check the machine", command=self._checkup).pack(
            fill="x", pady=1)

        info = ttk.LabelFrame(parent, text="Your VDO.Ninja values (type these into Game Capture)", padding=6)
        info.pack(fill="x", pady=6)
        self.vdo_text = tk.Text(info, height=4, width=38, wrap="word")
        self.vdo_text.pack(fill="x")
        self._refresh_vdo_text()
        ttk.Button(info, text="Generate fresh values", command=self._new_names).pack(
            anchor="w", pady=2)

        where = ttk.LabelFrame(parent, text="Your rough location", padding=6)
        where.pack(fill="x", pady=6)
        self.location = tk.StringVar(value="")
        ttk.Entry(where, textvariable=self.location, width=38).pack(fill="x")
        ttk.Label(where, foreground="#666", wraplength=280, justify="left",
                  text=("Type where you are, in your own words - \"Berlin, DE\" or "
                        "\"rural Ontario\" is enough. This is only what you type. It is "
                        "NOT looked up from your IP address, your timezone, your "
                        "hostname or anything else your machine knows, and this tool "
                        "does no lookup of any kind. It travels with the session so the "
                        "report can say which two places a figure describes.")
                  ).pack(anchor="w", pady=(4, 0))

    def _build_main(self, parent: ttk.Frame) -> None:
        # 1. Start Spout sender -------------------------------------------------
        wire = ttk.LabelFrame(parent, text="1 - Publish the pattern (Spout)", padding=6)
        wire.pack(fill="x")
        row = ttk.Frame(wire)
        row.pack(fill="x")
        self.btn_sender = ttk.Button(row, text="Start Spout sender", style="Go.TButton",
                                     command=self._toggle_sender)
        self.btn_sender.pack(side="left")
        self.sender_status = ttk.Label(row, text="not publishing", foreground="#a00")
        self.sender_status.pack(side="left", padx=8)
        ttk.Label(wire, foreground="#666", wraplength=800, justify="left",
                  text=("The tool publishes the pattern itself; nothing is run from a "
                        "terminal. A sender started from inside the product repository's "
                        "folder cannot register - the tree carries a Low mandatory label "
                        "and Spout's registry write is denied there (err=5). Run the tool "
                        "from a normal folder such as your Desktop.")
                  ).pack(anchor="w")

        # 2. Start Game Capture -------------------------------------------------
        app_box = ttk.LabelFrame(parent, text="2 - Start Game Capture (headless, "
                                             "instrumented)", padding=6)
        app_box.pack(fill="x", pady=6)
        row2 = ttk.Frame(app_box)
        row2.pack(fill="x")
        self.btn_app = ttk.Button(row2, text="Start Game Capture", style="Go.TButton",
                                  command=self._toggle_app)
        self.btn_app.pack(side="left")
        self.app_status = ttk.Label(row2, text="not running", foreground="#a00")
        self.app_status.pack(side="left", padx=8)
        row3 = ttk.Frame(app_box)
        row3.pack(fill="x", pady=(4, 0))
        ttk.Label(row3, text="game-capture.exe").pack(side="left")
        ttk.Entry(row3, textvariable=self.exe_path).pack(side="left", fill="x",
                                                         expand=True, padx=4)
        ttk.Button(row3, text="Browse", command=self._browse_exe).pack(side="left")
        self.app_detail = ttk.Label(app_box, text="", foreground="#666", wraplength=800,
                                    justify="left")
        self.app_detail.pack(anchor="w")

        # 3. The preview and the two badges ------------------------------------
        prev = ttk.LabelFrame(parent, text="3 - OBS virtual camera preview "
                                          "(the measurement's own frames)", padding=6)
        prev.pack(fill="both", expand=True, pady=6)
        head = ttk.Frame(prev)
        head.pack(fill="x")
        ttk.Label(head, text="Camera").pack(side="left")
        self.device_box = ttk.Combobox(head, textvariable=self.device, width=34,
                                       state="readonly")
        self.device_box.pack(side="left", padx=4)
        ttk.Button(head, text="Refresh list", command=self._list_devices).pack(side="left")
        ttk.Button(head, text="Open preview", command=self._open_preview).pack(
            side="left", padx=4)
        ttk.Button(head, text="Close preview", command=self._close_preview).pack(
            side="left")
        self.canvas = tk.Canvas(prev, width=760, height=428, background="#101010",
                                highlightthickness=0)
        self.canvas.pack(fill="both", expand=True, pady=4)
        ttk.Label(prev, textvariable=self.badges, font=("Consolas", 10),
                  justify="left").pack(anchor="w")
        ttk.Label(prev, textvariable=self.geometry_text, foreground="#666",
                  justify="left", wraplength=800).pack(anchor="w")

        # the run and the result ------------------------------------------------
        run_box = ttk.LabelFrame(parent, text="4 - The run", padding=6)
        run_box.pack(fill="x", pady=(0, 6))
        row4 = ttk.Frame(run_box)
        row4.pack(fill="x")
        ttk.Label(row4, text="Seconds").pack(side="left")
        self.seconds = tk.StringVar(value=str(int(RUN_SECONDS_DEFAULT)))
        ttk.Spinbox(row4, from_=5, to=300, textvariable=self.seconds, width=5).pack(
            side="left", padx=(2, 10))
        self.btn_run = ttk.Button(row4, text="Start run (host)", style="Go.TButton",
                                  command=self._start_run)
        self.btn_run.pack(side="left")
        ttk.Button(row4, text="Stop", command=self._stop).pack(side="left", padx=4)
        self.run_status = ttk.Label(run_box, text="idle", foreground="#666",
                                    justify="left", wraplength=900)
        self.run_status.pack(anchor="w")

        res = ttk.LabelFrame(parent, text="5 - Result", padding=6)
        res.pack(fill="both", expand=True)
        self.result_text = tk.Text(res, height=10, wrap="word")
        self.result_text.pack(fill="both", expand=True)
        row5 = ttk.Frame(res)
        row5.pack(fill="x")
        ttk.Button(row5, text="Export report", command=self._export).pack(side="left")
        ttk.Button(row5, text="Copy report text", command=self._copy_report).pack(
            side="left", padx=4)
        self.trust = ttk.Label(parent, foreground="#666", justify="left", wraplength=900)
        self.trust.pack(anchor="w", pady=(4, 0))
        self._set_trust_line()
        self.status_bar = ttk.Label(self.root, textvariable=self.status, anchor="w",
                                    relief="sunken", padding=4)
        self.status_bar.pack(fill="x", side="bottom")

    # -- small helpers -------------------------------------------------------

    def _refresh_vdo_text(self) -> None:
        n = self.names
        self.vdo_text.configure(state="normal")
        self.vdo_text.delete("1.0", "end")
        self.vdo_text.insert("end",
                             f"Room: {n['room']}\nStream ID: {n['stream']}\n"
                             f"Password: {n['password']}\n\nYour view URL (share this "
                             f"with your partner):\n{n['view_url']}\n")
        self.vdo_text.configure(state="disabled")

    def _new_names(self) -> None:
        self.names = make_vdo_names()
        self._refresh_vdo_text()
        self.status.set("Fresh room/stream/password generated.")

    def _on_role(self) -> None:
        host = self.role.get() == "host"
        self.rail["pair"].configure(state="normal" if host else "disabled")
        self.rail["join"].configure(state="disabled" if host else "normal")
        self.rail["arm"].configure(state="normal" if host else "disabled")
        self.btn_run.configure(text="Start run (host)" if host else
                               "Wait for the host (guest)")
        self.status.set(f"This machine is the {'host' if host else 'guest'}.")

    def _set_trust_line(self) -> None:
        exe = sys.executable
        digest = sha256_of(exe)
        try:
            size = os.path.getsize(exe)
        except OSError:
            size = 0
        where = self.tool_dir
        inside = inside_workspace_tree(where)
        lines = [
            "Who made this: the Game Capture project's own latency tool. It installs "
            "nothing.",
            "What it talks to: the magic-wormhole rendezvous/relay servers for pairing, "
            "and nothing else. VDO.Ninja is reached only through your own OBS and Game "
            "Capture.",
            "What it writes: the generated OBS scene collections "
            "(%APPDATA%\\obs-studio\\basic\\scenes\\latency-tool*.json), a copy of the "
            "shader in its own folder, and its reports in " + self.runs_dir,
            f"This program: {exe}  {size} bytes  sha256 {digest}",
        ]
        if inside:
            lines.append(
                "WARNING: this tool is running from inside the product repository "
                f"({where}). The tree carries a Low mandatory label, so Spout's sender "
                "registry write is denied from here (err=5) and the pattern will not "
                "publish. Move the folder somewhere normal (Desktop or Documents) and "
                "start it again.")
        self.trust.configure(text="\n".join(lines))

    def _list_devices(self) -> None:
        try:
            devices = probe_capture.list_directshow_video_devices()
        except Exception as exc:
            devices = []
            self.status.set(f"device enumeration failed: {exc}")
        self.device_box.configure(values=devices)
        if devices and not any("OBS Virtual Camera" == d for d in devices):
            self.status.set("No device named 'OBS Virtual Camera'. Start OBS's virtual "
                            "camera, then Refresh list.")
        elif devices:
            self.status.set(f"{len(devices)} camera(s) found.")

    def _browse_exe(self) -> None:
        path = filedialog.askopenfilename(
            title="game-capture.exe", filetypes=[("Executable", "*.exe")])
        if path:
            self.exe_path.set(path)

    # -- step 1: checkup -----------------------------------------------------

    def _checkup(self) -> None:
        rows: List[str] = []
        version = f"{sys.version_info.major}.{sys.version_info.minor}." \
                  f"{sys.version_info.micro}"
        rows.append(("Python", f"{version}", True))
        rows.append(("tkinter", "present", True))
        rows.append(("numpy / opencv", versions_line(), True))
        scenes = obs_scene.scenes_dir()
        rows.append(("OBS scenes folder", scenes, os.path.isdir(scenes)))
        profile = obs_scene.read_profile()
        rows.append(("OBS base canvas",
                     f"{profile.base_cx}x{profile.base_cy}" if profile.base_cx else
                     "no profile found: open OBS once, close it",
                     bool(profile.base_cx)))
        rows.append(("OBS Spout2 plugin", obs_scene.shader_plugin_dir(),
                     os.path.isdir(obs_scene.shader_plugin_dir())))
        try:
            shader = obs_scene.resolve_shader()
            rows.append(("SBS unpack shader", shader, True))
        except obs_scene.SceneError as exc:
            rows.append(("SBS unpack shader", str(exc), False))
        try:
            ffmpeg = cs.resolve_ffmpeg()
            rows.append(("LGPL ffmpeg (capture)", ffmpeg, True))
        except cs.CaptureServiceError as exc:
            rows.append(("LGPL ffmpeg (capture)", str(exc), False))
        inside = inside_workspace_tree(self.tool_dir)
        rows.append(("tool folder is outside the repo tree",
                     self.tool_dir + ("  (INSIDE - Spout will be refused)" if inside
                                      else ""), not inside))
        devices = []
        try:
            devices = probe_capture.list_directshow_video_devices()
        except Exception as exc:
            rows.append(("camera enumeration", f"{type(exc).__name__}: {exc}", False))
        rows.append(("OBS Virtual Camera present",
                     "yes" if "OBS Virtual Camera" in devices else
                     f"no - found {devices}", "OBS Virtual Camera" in devices))
        self._list_devices()
        report = "\n".join(f"{'OK  ' if ok else 'FAIL'}  {name}: {detail}"
                           for name, detail, ok in rows)
        self.result_text.delete("1.0", "end")
        self.result_text.insert("end", "Checklist\n=========\n" + report + "\n")
        first_bad = next((name for name, _d, ok in rows if not ok), "")
        self.status.set("Checklist complete." + (f" Fix: {first_bad}" if first_bad
                                                 else " Everything green."))

    # -- step 2: the scene collection ---------------------------------------

    def _prepare_scene(self) -> None:
        partner_url = ""
        if self.partner_payload is not None:
            partner_url = str(self.partner_payload.session.get("own_view_url", ""))
        elif self.role.get() == "host":
            partner_url = ""
        else:
            partner_url = str(self.names["view_url"])
        if not partner_url:
            answer = messagebox.askyesno(
                "No partner URL yet",
                "The partner's view URL is not known yet, so the generated collection "
                "would have no picture in its right half.\n\nPair first (step 3), then "
                "come back.\n\nWrite the collection anyway, with YOUR OWN view URL in "
                "the right half? That is the solo rehearsal (Mode B: your pattern "
                "returning to you on your own clock).")
            if not answer:
                return
            partner_url = str(self.names["view_url"])
        result = obs_scene.generate(self.tool_dir, partner_url,
                                    own_view_url=str(self.names["view_url"]))
        self.result_text.delete("1.0", "end")
        self.result_text.insert("end", result.summary() + "\n")
        if result.ok:
            self.status.set("Scene collection written. In OBS: Scene Collection menu.")
        else:
            self.status.set("Scene collection refused: " + " ".join(result.errors))

    def _paste_invite(self) -> None:
        """The manual fallback for pairing, which is the path that works today.

        The rendezvous server is a third party and the magic-wormhole client this
        tool ships against cannot speak its protocol (see ``_new_channel``), so the
        paste path is not a backup: it is how a session starts until that is fixed.
        """
        text = paste_dialog(self.root, "Paste invite text",
                            "Paste the whole invite line the other person sent, "
                            "including the outer braces:")
        if not text:
            return
        try:
            payload = sess.parse_manual_session(text)
        except sess.SessionError as exc:
            messagebox.showerror("Invite refused", str(exc))
            return
        self.partner_payload = payload
        own = SessionPayload(session=self._session_dict(
            "partner" if payload.role == "host" else "host"),
            probe=json.loads(sess.build_probe_payload(
                "partner" if payload.role == "host" else "host",
                str(self.names["view_url"]), ramp_hz=RAMP_HZ,
                channel="manual").to_json()))
        self.payload = own
        self._clipboard(own.to_json())
        self.status.set(
            f"Invite accepted (their role: {payload.role}, their view URL: "
            f"{payload.session.get('own_view_url')}). Your reply is on the clipboard - "
            "send it back the same way. Pairing by paste means the relay handshake for "
            "the clock offset is unavailable; use a direct endpoint, which the "
            "'Measure the clocks' step advertises.")

    def _paste_samples(self) -> None:
        text = paste_dialog(self.root, "Paste samples",
                            "Paste the whole samples blob the other person sent:")
        if not text:
            return
        try:
            side = sess.parse_manual_samples(text)
        except sess.SessionError as exc:
            messagebox.showerror("Samples refused", str(exc))
            return
        self.partner_side = side
        self.status.set(f"Accepted {len(side.samples)} samples from the partner "
                        f"({side.location or 'location not given'}).")
        if self.own_side is not None and self.offset is not None:
            try:
                self.report = remote.merge_report(self.own_side, side, self.offset,
                                                  offset_after=self.offset_after)
                self.result_text.delete("1.0", "end")
                self.result_text.insert("end", remote.format_text(self.report))
                self.status.set(self.report.headline())
            except Exception as exc:
                self.status.set(f"could not merge: {type(exc).__name__}: {exc}")

    # -- pairing -------------------------------------------------------------

    def _create_invite(self) -> None:
        if self._busy:
            self.status.set(f"busy: {self._busy}")
            return
        self._busy = "creating the invite"
        probe = sess.build_probe_payload(
            "host", str(self.names["view_url"]), ramp_hz=RAMP_HZ,
            channel="magic-wormhole")
        payload = SessionPayload(
            session=self._session_dict("host"),
            probe=json.loads(probe.to_json()),
        )
        self.payload = payload
        self._run_worker("allocate the invite code", self._allocate_worker,
                         payload.to_json())

    def _session_dict(self, role: str) -> Dict[str, object]:
        return {
            "role": role,
            "room": self.names["room"], "stream": self.names["stream"],
            "password": self.names["password"],
            "own_view_url": self.names["view_url"],
            "canvas": list(CANVAS), "ramp_hz": RAMP_HZ,
            "sender": "latency-tool",
            # Free text the person typed.  Nothing derives it and nothing reads it.
            "location": self.location.get().strip()[:120],
        }

    def _allocate_worker(self, blob: str) -> None:
        try:
            channel = new_channel()
            try:
                channel.allocate()
            except Exception as exc:
                raise sess.CoordError(channel_hint(exc)) from exc
            self.channel = channel
            self.events.put(("invite-code", channel.code))
            self.events.put(("status", f"Invite code: {channel.code}. Waiting for the "
                                       "partner (up to 3 minutes)..."))
            text = channel.receive(timeout=PAIR_TIMEOUT_S)
            payload = SessionPayload.from_json(text)
            self.partner_payload = payload
            # The guest sent its payload and is waiting for the host's: without this
            # reply it gets no start instant and no stream URL, and hangs until its
            # timeout.  ``blob`` is the payload ``_create_invite`` built.
            channel.send(blob)
            self.events.put(("partner-payload", payload))
            self.events.put(("status", "Partner connected."))
        except Exception as exc:
            self.events.put(("error", f"pairing failed: {type(exc).__name__}: {exc}"))

    def _join(self) -> None:
        code = simpledialog_code(self.root)
        if not code:
            return
        if self._busy:
            self.status.set(f"busy: {self._busy}")
            return
        self._busy = "joining"
        payload = SessionPayload(
            session=self._session_dict("partner"),
            probe=json.loads(sess.build_probe_payload(
                "partner", str(self.names["view_url"]), ramp_hz=RAMP_HZ,
                channel="magic-wormhole").to_json()),
        )
        self._run_worker("join", self._join_worker, code, payload.to_json())

    def _join_worker(self, code: str, blob: str) -> None:
        try:
            channel = new_channel()
            try:
                channel.set_code(code)
            except Exception as exc:
                raise sess.CoordError(channel_hint(exc)) from exc
            self.channel = channel
            channel.send(blob)
            text = channel.receive(timeout=PAIR_TIMEOUT_S)
            payload = SessionPayload.from_json(text)
            self.partner_payload = payload
            self.events.put(("partner-payload", payload))
            self.events.put(("status", "Connected to the host."))
        except Exception as exc:
            self.events.put(("error", f"join failed: {type(exc).__name__}: {exc}"))

    # -- step 4: the offset --------------------------------------------------

    def _measure_offset(self) -> None:
        if self.partner_payload is None:
            messagebox.showinfo("No partner yet",
                                "Pair first (step 3). The agreed start instant lives on "
                                "the host's clock and is corrected by the offset, so "
                                "without a partner there is nothing to measure.")
            return
        if self._busy:
            self.status.set(f"busy: {self._busy}")
            return
        self._busy = "measuring the clocks"
        role = self.role.get()
        self._run_worker("measure the offset", self._offset_worker, role)

    def _offset_worker(self, role: str) -> None:
        from latency_probe.coord import (CoordError, handshake_over_channel,
                                         run_offset_client, serve_offset_handshake)
        try:
            if role == "host":
                try:
                    endpoint_box: Dict[str, str] = {}

                    def ready(endpoint: str) -> None:
                        endpoint_box["endpoint"] = endpoint

                    def serve() -> None:
                        # Advertised in the payload, but the guest already connected
                        # through the channel in this build; the direct path is tried
                        # first and the relay is the fallback.
                        result, _ = serve_offset_handshake(bind="0.0.0.0", port=0,
                                                           samples=9, ready=ready,
                                                           timeout_s=20.0)
                        endpoint_box["result"] = result  # type: ignore[assignment]

                    thread = threading.Thread(target=serve, daemon=True)
                    thread.start()
                    time.sleep(0.2)
                    endpoint = endpoint_box.get("endpoint", "")
                    self.events.put(("status", f"Direct offset endpoint {endpoint}; "
                                               "if the partner cannot reach it the "
                                               "relay is used instead."))
                    thread.join(timeout=22.0)
                    result = endpoint_box.get("result")  # type: ignore[assignment]
                    if result is None:
                        raise CoordError("the partner did not reach the direct "
                                         "endpoint within 20 s")
                except Exception as direct_exc:
                    self.events.put(("status", f"Direct handshake not used "
                                               f"({direct_exc}); using the relay."))
                    result = handshake_over_channel(self.channel, is_host=True, samples=9)
                view = remote.OffsetView.from_offset_result(
                    result, at_utc_ms=int(time.time() * 1000))
            else:
                # The guest only ANSWERS the host's four timestamps.  ``clock.py``
                # builds that result with ``role="partner"`` and no samples, and
                # ``OffsetResult.require_measured()`` refuses exactly that -- by
                # design, because the host owns the offset.  Asking the guest for a
                # measured offset therefore always failed, the guest reported
                # "offset handshake failed" forever, and ``self.offset`` was never
                # set.  The guest answered the handshake; say so and stop.
                handshake_over_channel(self.channel, is_host=False, samples=9)
                self.events.put((
                    "status",
                    "Guest: answered the host's offset handshake (9 exchanges). The "
                    "host owns the offset and shows the figure; this side is not given "
                    "a one-way number, because it holds no measured offset."))
                return
            self.events.put(("offset", view))
        except Exception as exc:
            self.events.put(("error", f"offset handshake failed: "
                                      f"{type(exc).__name__}: {exc}"))

    # -- step 5/6: arm and run ----------------------------------------------

    def _arm(self) -> None:
        if self.own_side is None:
            self.status.set("Capture something first: open the preview and press Start "
                            "run, or run the offline gate.")
            return
        if self.offset is None:
            self.status.set("Arm refused: no measured clock offset. Measure the clocks "
                            "first - the start instant is placed on the host's clock and "
                            "corrected by the offset.")
            return
        self.status.set("Armed. Both sides wait for the agreed instant, corrected by "
                        "the offset.")

    def _start_run(self) -> None:
        if self.role.get() != "host" and self.partner_payload is None:
            self.status.set("As the guest, join an invite before a run.")
            return
        if self.role.get() == "host" and self.offset is None:
            # Hard block, per the design: the start instant is placed on the host's
            # clock and corrected by the offset, so without one the two capture
            # windows cannot be made to overlap and no figure can be produced.
            self.status.set("Refusing to run without a measured clock offset: the two "
                            "capture windows could not be made to overlap. Press "
                            "'Measure the clocks'.")
            return
        if not self.service.open_:
            self.status.set("No camera open. Pick the OBS virtual camera and press "
                            "'Open preview' first.")
            return
        if self._busy:
            self.status.set(f"busy: {self._busy}")
            return
        self._busy = "capturing"
        self._stop_run.clear()
        seconds = float(self.seconds.get() or RUN_SECONDS_DEFAULT)
        self._run_worker("run", self._run_worker, seconds)

    def _run_worker(self, seconds: float) -> None:
        try:
            offset_s = (self.offset.offset_ms / 1000.0) if self.offset else 0.0
            start_ms = sess.next_start_utc_ms(10.0)
            self.events.put(("status", "Capturing. Both sides are waiting for the "
                                       "agreed instant."))
            if self.payload is not None:
                self.payload.probe["start_utc_ms"] = start_ms
            skew = sess.wait_for_start(
                start_ms, offset_s if self.role.get() != "host" else 0.0)
            self.events.put(("status", f"Run started, {skew:+.1f} ms of skew past the "
                                       "agreed instant."))
            side = self.service.capture_session(
                seconds, mode="partner", ramp_hz=RAMP_HZ, sender="latency-tool",
                location=self.location.get().strip()[:120],
                abort=self._stop_run,
                progress=lambda st: self.events.put(("progress", st)))
            self.own_side = side
            self.events.put(("side", side))
            if self.role.get() != "host":
                # The guest sends its samples and is shown no figure at all: it holds
                # no measured offset of its own, and a one-way number without the
                # correction reads as a plausible latency.
                if self.channel is None:
                    self.events.put(("error", "no channel to send the samples on"))
                    return
                info = sess.send_samples(self.channel, side)
                self.events.put(("status", f"Samples sent ({info['chunks']} chunks, "
                                           f"{info['bytes']} bytes). The host has the "
                                           "result."))
                return
            partner = self.partner_side
            if partner is None and self.channel is not None:
                try:
                    self.events.put(("status", "Waiting for the partner's samples..."))
                    partner = sess.receive_samples(self.channel)
                except Exception as exc:
                    self.events.put(("status", f"The partner's samples did not arrive "
                                               f"({exc}). Paste them by hand, or export "
                                               "the one direction that did arrive."))
            self.partner_side = partner
            report = remote.merge_report(side, partner, self.offset,
                                         offset_after=self.offset_after)
            if partner is not None and not report.partner_location and self.partner_payload:
                # The guest's own typed location, from the pairing payload. Nothing
                # derives it and nothing resolves it.
                report.partner_location = str(
                    self.partner_payload.session.get("location", ""))[:120]
            self.report = report
            self.events.put(("report", report))
        except Exception as exc:
            self.events.put(("error", f"run failed: {type(exc).__name__}: {exc}"))

    def _stop(self) -> None:
        self._stop_run.set()
        self.status.set("Stop requested.")

    # -- export --------------------------------------------------------------

    def _export(self) -> None:
        if self.report is None:
            self.status.set("Nothing to export yet.")
            return
        os.makedirs(self.runs_dir, exist_ok=True)
        tag = time.strftime("%Y%m%d-%H%M%S")
        text = remote.format_text(self.report)
        payload = self.report.to_dict()
        payload["samples"] = {
            "host": [s.to_list() for s in (self.own_side.samples if self.own_side else [])],
            "partner": [s.to_list() for s in (self.partner_side.samples
                                              if self.partner_side else [])],
        }
        json_path = os.path.join(self.runs_dir, f"latency-tool-{tag}.json")
        txt_path = os.path.join(self.runs_dir, f"latency-tool-{tag}.txt")
        with open(json_path, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, indent=2)
            fh.write("\n")
        with open(txt_path, "w", encoding="utf-8") as fh:
            fh.write(text)
        self.status.set(f"Exported {json_path} and {txt_path}")

    def _copy_report(self) -> None:
        if self.report is None:
            return
        self._clipboard(remote.format_text(self.report))

    def _copy_invite(self) -> None:
        channel = self.channel
        if channel is not None and channel.code:
            self._clipboard(f"latency-tool invite code: {channel.code}")
            return
        if self.payload is not None:
            self._clipboard(self.payload.to_json())
            return
        self.status.set("No invite yet.")

    def _copy_samples(self) -> None:
        if self.own_side is None:
            self.status.set("No samples yet.")
            return
        self._clipboard(sess.blob_encode(self.own_side))
        self.status.set(f"Copied {len(self.own_side.samples)} samples as text.")

    def _clipboard(self, text: str) -> None:
        try:
            self.root.clipboard_clear()
            self.root.clipboard_append(text)
            self.status.set("Copied to the clipboard.")
        except tk.TclError as exc:
            self.status.set(f"clipboard failed: {exc}")

    # -- preview and badges --------------------------------------------------

    def _open_preview(self) -> None:
        name = self.device.get()
        if not name:
            self.status.set("Choose a camera first.")
            return
        try:
            source = cs.dshow_source(name, CANVAS[0], CANVAS[1], 60)
            self.service.close()
            self.service.open(source)
        except Exception as exc:
            self.status.set(f"could not open {name!r}: {type(exc).__name__}: {exc}")
            return
        self.status.set(f"Preview open on {name!r}. Waiting for frames...")
        self.root.after(400, self._probe_geometry_async)

    def _probe_geometry_async(self) -> None:
        def work() -> None:
            geo = self.service.probe_geometry(timeout_s=10.0)
            self.events.put(("geometry", geo))
        threading.Thread(target=work, name="geometry-probe", daemon=True).start()

    def _close_preview(self) -> None:
        self.service.close()
        self.canvas.delete("all")
        self.status.set("Preview closed.")

    def _toggle_sender(self) -> None:
        if self.publisher.running:
            self.publisher.stop()
            self.btn_sender.configure(text="Start Spout sender")
            self.sender_status.configure(text="not publishing", foreground="#a00")
            self.status.set("Spout sender stopped.")
            return
        self.publisher.start("latency-tool", CANVAS, FPS, RAMP_HZ)
        self.btn_sender.configure(text="Stop Spout sender")
        self.sender_status.configure(text="starting...", foreground="#a60")
        self.root.after(1200, self._sender_state)

    def _sender_state(self) -> None:
        if self.publisher.error:
            self.sender_status.configure(text="failed", foreground="#a00")
            self.result_text.delete("1.0", "end")
            self.result_text.insert("end", self.publisher.error + "\n")
            self.status.set("Spout refused to publish: see the panel.")
            self.btn_sender.configure(text="Start Spout sender")
            return
        if self.publisher.running:
            rate = self.publisher.stats.get("rate_hz")
            self.sender_status.configure(
                text=f"published {self.publisher.stats.get('published', 0)} frames"
                     + (f" at {rate} fps" if rate else ""), foreground="#080")
            self.status.set(self.publisher.label)
            return
        self.btn_sender.configure(text="Start Spout sender")
        self.sender_status.configure(text="not publishing", foreground="#a00")

    def _toggle_app(self) -> None:
        if self.app.running:
            self.app.stop()
            self.btn_app.configure(text="Start Game Capture")
            self.app_status.configure(text="not running", foreground="#a00")
            return
        seconds = float(self.seconds.get() or RUN_SECONDS_DEFAULT)
        self.app.start(self.exe_path.get(), self.names["room"], self.names["stream"],
                       self.names["password"], "latency-tool", seconds, self.runs_dir)
        if self.app.error:
            self.app_status.configure(text="failed", foreground="#a00")
            self.status.set(self.app.error)
            return
        self.btn_app.configure(text="Stop Game Capture")
        self.app_status.configure(text="running", foreground="#080")
        self.app_detail.configure(
            text="command: " + " ".join(self.app.command) +
                 f"\nGAME_CAPTURE_PIPELINE_DIAG=1, GAME_CAPTURE_RTC_LOG removed from the "
                 f"child environment (any value enables a 74 MB log), "
                 f"VERSUS_FRAME_TRACE={self.app.trace_path} (a fresh path per run, "
                 f"because the trace truncates on open)\nstdout -> {self.app.log_path}")

    def _pump(self) -> None:
        """One place where worker threads hand results to the window."""
        try:
            while True:
                kind, payload = self.events.get_nowait()
                if kind == "status":
                    self.status.set(str(payload))
                elif kind == "invite-code":
                    self.status.set(f"Invite code: {payload} - read it to your partner.")
                elif kind == "partner-payload":
                    role = payload.session.get("role") if payload else "?"
                    self.status.set(f"Partner connected (their role: {role}). Their view "
                                    f"URL: {payload.session.get('own_view_url')}")
                    self._busy = ""
                elif kind == "offset":
                    self.offset = payload
                    self.result_text.delete("1.0", "end")
                    self.result_text.insert("end", payload.row() + "\n")
                    self.status.set("Offset measured.")
                    self._busy = ""
                elif kind == "geometry":
                    self._on_geometry(payload)
                elif kind == "progress":
                    st = payload
                    self.run_status.configure(
                        text=f"{st['elapsed_s']:>5.1f}s  samples {st['samples']:<5} "
                             f"decoded {st['frames_decoded']:<6} "
                             f"rejected {st['rejected']}")
                elif kind == "side":
                    side = payload
                    self.result_text.delete("1.0", "end")
                    self.result_text.insert(
                        "end", f"Captured: {len(side.samples)} samples from "
                               f"{side.frames_read} frames, {side.rejected} rejected, "
                               f"{side.frames_dropped_by_decoder} dropped by the "
                               f"decoder.\n")
                    if side.reject_reasons:
                        self.result_text.insert("end",
                                                f"rejections: {side.reject_reasons}\n")
                    self._busy = ""
                elif kind == "report":
                    self.report = payload
                    self.result_text.delete("1.0", "end")
                    self.result_text.insert("end", remote.format_text(payload))
                    self.status.set(payload.headline())
                    self._busy = ""
                elif kind == "status-badges":
                    self.badges.set(str(payload))
                elif kind == "error":
                    self._busy = ""
                    self.status.set(str(payload))
                    self.result_text.insert("end", str(payload) + "\n")
        except queue.Empty:
            pass
        self._draw_preview()
        self._update_badges()
        if self.publisher.running:
            self._sender_state()
        if self.app.running:
            pass
        elif self.btn_app.cget("text") == "Stop Game Capture":
            self.btn_app.configure(text="Start Game Capture")
            self.app_status.configure(text="not running", foreground="#a00")
        self.root.after(100, self._pump)

    def _on_geometry(self, geo: cs.Geometry) -> None:
        self.geometry_text.set(
            f"geometry: {geo.name}  frame {geo.frame_size}  "
            f"left {list(geo.ref_xy)}  right {list(geo.recv_xy)}  "
            f"{'(probed on a real frame)' if geo.probed else '(not probed)'}\n"
            + (geo.detail or ""))
        if not geo.probed and geo.detail:
            self.result_text.delete("1.0", "end")
            self.result_text.insert("end", geo.detail + "\n")
        if self.service.static_warning:
            self.result_text.insert("end", self.service.static_warning + "\n")

    def _draw_preview(self) -> None:
        now = time.perf_counter()
        if now - self._last_preview < 1.0 / PREVIEW_HZ:
            return
        self._last_preview = now
        frame = self.service.latest()
        if frame is None:
            return
        width = max(320, self.canvas.winfo_width() or 760)
        height = max(180, self.canvas.winfo_height() or 428)
        fh, fw = frame.shape[0], frame.shape[1]
        scale = max(1, min(fw // width or 1, fh // height or 1))
        small = frame[::scale, ::scale, ::-1]
        if not small.flags["C_CONTIGUOUS"]:
            small = np.ascontiguousarray(small)
        try:
            self._preview_photo = tk.PhotoImage(data=small.tobytes(),
                                                width=small.shape[1],
                                                height=small.shape[0],
                                                format="RGB")
        except tk.TclError as exc:
            self.status.set(f"preview render failed: {exc}")
            return
        self.canvas.delete("all")
        self.canvas.create_image(width // 2, height // 2, image=self._preview_photo)

    def _update_badges(self) -> None:
        now = time.perf_counter()
        if now - self._last_badge < 1.0 / BADGE_HZ:
            return
        self._last_badge = now
        if not self.service.open_:
            self.badges.set("LEFT: your pattern - no camera open\n"
                            "RIGHT: partner's - no camera open")
            return
        if self._busy == "capturing":
            # Disabled during a run so the badges cannot steal decoder time from the
            # measurement's samples.
            self.badges.set("LEFT: your pattern - badges paused during the run\n"
                            "RIGHT: partner's - badges paused during the run")
            return
        frame = self.service.latest()
        if frame is None:
            self.badges.set("LEFT: your pattern - waiting for a frame\n"
                            "RIGHT: partner's - waiting for a frame")
            return

        def work(img: np.ndarray) -> None:
            ref, recv, err = cs.decode_one(img, self.service.geometry)
            now_ms = time.time() * 1000.0
            left = (f"LEFT: your pattern - ok, {now_ms - ref.utc_ms:.0f} ms old"
                    if ref else f"LEFT: your pattern - {err}")
            right = (f"RIGHT: partner's - ok, {now_ms - recv.utc_ms:.0f} ms old"
                     if recv else ("RIGHT: partner's - " + (err or "not decoded")))
            self.events.put(("status-badges", left + "\n" + right))

        threading.Thread(target=work, args=(frame,), daemon=True).start()

    # -- the worker plumbing -------------------------------------------------

    def _run_worker(self, what: str, fn: Callable, *args) -> None:
        def wrapped() -> None:
            try:
                fn(*args)
            except Exception as exc:  # a worker must never kill the window
                self.events.put(("error", f"{what}: {type(exc).__name__}: {exc}"))
            finally:
                self._busy = ""
        threading.Thread(target=wrapped, name=f"worker-{what}", daemon=True).start()

    def on_close(self) -> None:
        self.publisher.stop()
        self.app.stop()
        self.service.close()
        if self.channel is not None:
            try:
                self.channel.close()
            except Exception:
                pass
        self.root.destroy()


def versions_line() -> str:
    import numpy
    try:
        import cv2
        cv = cv2.__version__
    except Exception:
        cv = "not installed"
    return f"numpy {numpy.__version__}, opencv {cv}"


def default_app_path() -> str:
    here = os.path.dirname(os.path.abspath(__file__))
    node = here
    for _ in range(4):
        for name in ("game-capture-portable.exe", "game-capture.exe"):
            candidate = os.path.join(node, "native-qt", "dist", name)
            if os.path.isfile(candidate):
                return candidate
        node = os.path.dirname(node)
    return ""


def simpledialog_code(root: tk.Tk) -> str:
    from tkinter import simpledialog
    return simpledialog.askstring("Join", "Paste the invite code, or the whole invite "
                                          "text:", parent=root) or ""


def paste_dialog(root: tk.Tk, title: str, prompt: str) -> str:
    """A multi-line paste box.  The invite and the samples blob are both long."""
    from tkinter import simpledialog
    return simpledialog.askstring(title, prompt, parent=root) or ""


def channel_hint(exc: BaseException) -> str:
    """The one actionable message for a channel that cannot work at all."""
    return (
        f"the live magic-wormhole channel cannot be used: {type(exc).__name__}: {exc}. "
        "This is a dependency mismatch in tools/latency-probe's channel, not a network "
        "problem: against the magic-wormhole 0.24.0 installed here, create() rejects "
        "transit_helper and needs a Twisted reactor that is not installed, and the "
        "Wormhole object has no allocate(). That file is not this tool's to change. Use "
        "'Copy invite text' and 'Paste invite text' instead: pairing by paste, and "
        "pasting the samples blob, need no rendezvous server at all."
    )


def new_channel():
    """A live coordination channel, built by the probe's own class.

    See :func:`channel_hint` for why it may be unusable in this environment; the
    caller turns that failure into one message and falls back to the paste path.
    """
    from latency_probe.coord import WormholeChannel
    return WormholeChannel()


def main(argv=None) -> int:
    import argparse
    ap = argparse.ArgumentParser(description="latency-tool window")
    ap.add_argument("--tool-dir", default=default_tool_dir())
    ap.add_argument("--runs-dir", default=default_runs_dir())
    ap.add_argument("--game-capture", default=default_app_path())
    args = ap.parse_args(argv)
    root = tk.Tk()
    app = App(root, os.path.abspath(args.tool_dir), os.path.abspath(args.runs_dir),
              args.game_capture)
    root.protocol("WM_DELETE_WINDOW", app.on_close)
    app._on_role()
    root.mainloop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
