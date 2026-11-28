"""Build the one-dir PyInstaller bundle and zip it.

Run with the interpreter that has PyInstaller in it
(``tools/latency-probe/.venv`` on this machine):

    & tools\\latency-probe\\.venv\\Scripts\\python.exe tools\\latency-tool\\build.py

What the bundle carries and why:

* ``latency_probe`` -- the measurement core, as a top-level package, collected from
  ``tools/latency-probe`` with its submodules named explicitly.  It is not installed
  anywhere, so nothing else would find it.
* ``SpoutGL`` and ``OpenGL`` -- ``--collect-all``, because ``OpenGL`` resolves its
  platform and array backends dynamically and static analysis misses them.
* the SBS unpack shader -- the tool also has a source-tree fallback, but a bundle
  must  not depend on the repository being present.
* the repository's LGPL ``ffmpeg.exe`` plus its DLLs, next to the exe -- the tool
  pipes the virtual camera through it instead of ``cv2.VideoCapture`` so that no
  GPL-suspected binary is linked into this program (DESIGN.md section 13 Q10).
* **not** ``opencv_videoio_ffmpeg500_64.dll``.  Measured on this host:
  ``cv2.VideoCapture(index, cv2.CAP_DSHOW)`` opens a device and reads frames with
  that DLL renamed away, so live DirectShow capture does not need it; excluding it
  removes the one GPL-suspected file from the bundle and 29.4 MB with it.  The
  ``OpenCvSource`` fallback still works for live devices; it would not read a video
  *file*, which is why ``offline.py``'s file path uses ffmpeg.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
NAME = "latency-tool"


def repo_root() -> str:
    node = HERE
    for _ in range(4):
        if os.path.isdir(os.path.join(node, "tools", "latency-probe")):
            return node
        node = os.path.dirname(node)
    raise SystemExit(f"could not find the repository root above {HERE!r}")


def build(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dist", default=os.path.join(HERE, "dist"))
    ap.add_argument("--work", default=os.path.join(HERE, "build"))
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--no-zip", action="store_true")
    ap.add_argument("--console", action="store_true",
                    help="keep a console window (development only; the shipped build "
                         "has none)")
    args = ap.parse_args(argv)

    root = repo_root()
    probe_dir = os.path.join(root, "tools", "latency-probe")
    if args.clean:
        for path in (args.dist, args.work):
            shutil.rmtree(path, ignore_errors=True)

    cmd = [
        sys.executable, "-m", "PyInstaller", "--noconfirm",
        "--name", NAME, "--onedir",
        "--distpath", args.dist, "--workpath", args.work,
        "--specpath", args.work,
        "--paths", probe_dir,
        "--hidden-import", "latency_probe",
        "--collect-all", "SpoutGL",
        "--collect-all", "OpenGL",
        "--exclude-module", "matplotlib",
        "--exclude-module", "tkinter.test",
        "--exclude-module", "test",
        "--exclude-module", "unittest",
        "--add-data", os.path.join(HERE, "shader", "sbs-alpha-unpack.shader") +
        os.pathsep + os.path.join("shader"),
        "--add-data", os.path.join(HERE, "DESIGN.md") + os.pathsep + ".",
    ]
    cmd.append("--console" if args.console else "--windowed")
    for extra in sorted(os.listdir(os.path.join(probe_dir, "latency_probe"))):
        if extra.endswith(".py"):
            cmd += ["--hidden-import", "latency_probe." + extra[:-3]]
    cmd.append(os.path.join(HERE, "run.py"))
    print(" ".join(cmd))
    code = subprocess.call(cmd)
    if code != 0:
        return code

    out = os.path.join(args.dist, NAME)
    # Remove the one GPL-suspected file.  Measured before shipping this: with it
    # renamed away, cv2.VideoCapture(index, cv2.CAP_DSHOW) still opens a device and
    # reads frames, so live capture -- the only thing this bundle uses cv2 for --
    # does not need it.  DESIGN.md Q10 stays open for a release gate; this at least
    # keeps the file out of the artifact.
    pruned = []
    cv2_dir = os.path.join(out, "_internal", "cv2")
    for name in os.listdir(cv2_dir) if os.path.isdir(cv2_dir) else []:
        if name.startswith("opencv_videoio_ffmpeg"):
            path = os.path.join(cv2_dir, name)
            pruned.append(f"{name} ({os.path.getsize(path) / 1048576:.1f} MB)")
            os.remove(path)
    if pruned:
        print("pruned from the bundle: " + ", ".join(pruned))

    # The LGPL ffmpeg, beside the exe, exactly where capture_service.resolve_ffmpeg
    # looks for it in a frozen build.  All seven of its DLLs are kept: measured here,
    # removing any single one of avcodec/avutil/avdevice/avformat/avfilter/swscale/
    # swresample makes ffmpeg.exe exit with 0xC0000135 (DLL not found) before it reads
    # a frame.
    ff_src = os.path.join(root, "native-qt", "third_party", "ffmpeg-win64", "bin")
    ff_dst = os.path.join(out, "ffmpeg")
    os.makedirs(ff_dst, exist_ok=True)
    copied = []
    if os.path.isdir(ff_src):
        for name in os.listdir(ff_src):
            if name.lower().endswith(".dll") or name.lower() == "ffmpeg.exe":
                shutil.copy2(os.path.join(ff_src, name), os.path.join(ff_dst, name))
                copied.append(name)
    print(f"copied {len(copied)} ffmpeg file(s) into {ff_dst}")

    total = sum(os.path.getsize(os.path.join(base, f))
                for base, _dirs, files in os.walk(out) for f in files)
    print(f"one-dir bundle {out}: {total / 1048576:.1f} MB")

    if not args.no_zip:
        zip_path = os.path.join(args.dist, NAME + ".zip")
        with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as zf:
            for base, _dirs, files in os.walk(out):
                for name in files:
                    full = os.path.join(base, name)
                    zf.write(full, os.path.join(NAME, os.path.relpath(full, out)))
        print(f"zip {zip_path}: {os.path.getsize(zip_path) / 1048576:.1f} MB")
    return 0


if __name__ == "__main__":
    raise SystemExit(build())
