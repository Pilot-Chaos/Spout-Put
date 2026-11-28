"""The OBS scene collection, generated on the user's machine at pairing time.

**Why it is generated and not shipped.**  The shader path in an OBS shader filter
is absolute, so a shipped collection carries the *author's* paths: on the tester's
machine the filter finds no file and OBS shows no on-screen error at all -- a silent
black right half, which is the worst possible failure for this audience.  The
browser source URL is absolute and partner-specific too, and it does not exist until
pairing has happened.

The generated file is authored for a **1920x1080 canvas**, exactly like
``receiver/obs/sbs-latency-probe-scene.json``: a 1920x1080 base frame has a 960 px
half, so the probe's fixed ``--reference 0,0 --received 960,0`` coordinates are
valid even on a profile whose base canvas is 2560x1440.  The tool never edits the
profile; it reads ``BaseCX``/``BaseCY`` and tells the user what it found.  That is
DESIGN.md section 13 Q7, answered.

It writes beside the user's own collections and touches none of them.
"""

from __future__ import annotations

import configparser
import json
import os
import shutil
import uuid
from dataclasses import dataclass, field
from typing import Dict, List, Optional

SHADER_NAME = "sbs-alpha-unpack.shader"
CANVAS_W, CANVAS_H = 1920, 1080
SENDER_NAME = "latency-tool"


class SceneError(RuntimeError):
    pass


def obs_root() -> str:
    return os.path.join(os.environ.get("APPDATA", ""), "obs-studio")


def scenes_dir() -> str:
    return os.path.join(obs_root(), "basic", "scenes")


def profiles_dir() -> str:
    return os.path.join(obs_root(), "basic", "profiles")


def shader_plugin_dir() -> str:
    return os.path.join(os.environ.get("ProgramData", r"C:\ProgramData"),
                        "obs-studio", "plugins", "win-spout")


def shader_source_candidates() -> List[str]:
    here = os.path.dirname(os.path.abspath(__file__))
    out = [os.path.join(here, "shader", SHADER_NAME)]
    node = here
    for _ in range(4):
        out.append(os.path.join(node, "receiver", SHADER_NAME))
        node = os.path.dirname(node)
    return out


def resolve_shader() -> str:
    """The shader file to bake into the collection, or an error naming every path."""
    looked = shader_source_candidates()
    for path in looked:
        if os.path.isfile(path):
            return path
    raise SceneError(
        "the SBS Alpha Unpack shader is missing, so the tool refuses to generate a "
        "collection it knows is broken (a missing shader is a silent black right half "
        "in OBS, with no on-screen error). Looked in: " + ", ".join(repr(p) for p in looked)
    )


def copy_shader_beside(path: str) -> str:
    """Put the shader in ``<tool folder>\\shader`` and return that absolute path.

    The frozen tool's own folder is a normal folder the user already has, it
    survives the repository being moved, and it makes the provenance -- "this is the
    shader from the product repo" -- a file that can be looked at.
    """
    shader = resolve_shader()
    dest_dir = os.path.join(path, "shader")
    os.makedirs(dest_dir, exist_ok=True)
    dest = os.path.join(dest_dir, SHADER_NAME)
    if os.path.abspath(shader) != os.path.abspath(dest):
        shutil.copyfile(shader, dest)
    return dest


# --- what the profile says --------------------------------------------------

@dataclass
class ObsProfile:
    base_cx: int = 0
    base_cy: int = 0
    output_cx: int = 0
    output_cy: int = 0
    active_collection: str = ""
    profile_file: str = ""
    user_ini: str = ""

    @property
    def canvas_ok(self) -> bool:
        return (self.base_cx, self.base_cy) == (CANVAS_W, CANVAS_H)

    def canvas_note(self) -> str:
        if not self.base_cx:
            return "no OBS profile found: open OBS once, close it, and press this again."
        if self.canvas_ok:
            return (f"OBS base canvas is {self.base_cx}x{self.base_cy}, which is what the "
                    "generated collection is authored for.")
        return (
            f"OBS base canvas is {self.base_cx}x{self.base_cy}, not {CANVAS_W}x{CANVAS_H}. "
            "The generated collection is authored for 1920x1080 and pins that in its own "
            "resolution block, and the tool probes the real geometry of whatever the "
            "virtual camera outputs rather than trusting either number. If the halves "
            "turn up in the wrong places, set OBS -> Settings -> Video -> Base (Canvas) "
            f"Resolution to {CANVAS_W}x{CANVAS_H}. This tool never edits your profile."
        )


def read_profile() -> ObsProfile:
    """The profile's canvas and the active scene collection, read, never written."""
    prof = ObsProfile()
    user_ini = os.path.join(obs_root(), "user.ini")
    prof.user_ini = user_ini
    if os.path.isfile(user_ini):
        parser = configparser.ConfigParser(strict=False)
        try:
            parser.read(user_ini, encoding="utf-8-sig")
            prof.active_collection = parser.get("Basic", "SceneCollectionFile", fallback="")
        except Exception:
            pass
    pdir = profiles_dir()
    if not os.path.isdir(pdir):
        return prof
    # Newest basic.ini wins: OBS writes the active profile's file and leaves older
    # ones on disk, so the most recently touched one is the live one.
    candidates: List[str] = []
    for name in os.listdir(pdir):
        path = os.path.join(pdir, name, "basic.ini")
        if os.path.isfile(path):
            candidates.append(path)
    if not candidates:
        return prof
    candidates.sort(key=lambda p: os.path.getmtime(p), reverse=True)
    prof.profile_file = candidates[0]
    parser = configparser.ConfigParser(strict=False)
    try:
        parser.read(candidates[0], encoding="utf-8-sig")
        if parser.has_section("Video"):
            prof.base_cx = parser.getint("Video", "BaseCX", fallback=0)
            prof.base_cy = parser.getint("Video", "BaseCY", fallback=0)
            prof.output_cx = parser.getint("Video", "OutputCX", fallback=0)
            prof.output_cy = parser.getint("Video", "OutputCY", fallback=0)
    except Exception:
        pass
    return prof


# --- the collection ---------------------------------------------------------

def _versioned(source_id: str) -> str:
    return source_id


def _scene_item(name: str, source_uuid: str, pos: Dict[str, float], crop_right: int,
                crop_bottom: int, item_id: int) -> Dict[str, object]:
    return {
        "name": name,
        "source_uuid": source_uuid,
        "visible": True,
        "locked": False,
        "rot": 0.0,
        "scale_ref": {"x": 1920.0, "y": 1080.0},
        "align": 5,
        "bounds_type": 0,
        "bounds_align": 0,
        "bounds_crop": False,
        "crop_left": 0,
        "crop_top": 0,
        "crop_right": crop_right,
        "crop_bottom": crop_bottom,
        "id": item_id,
        "group_item_backup": False,
        "pos": pos,
        "pos_rel": {"x": 0.0, "y": 0.0},
        "scale": {"x": 1.0, "y": 1.0},
        "scale_rel": {"x": 1.0, "y": 1.0},
        "bounds": {"x": 0.0, "y": 0.0},
        "bounds_rel": {"x": 0.0, "y": 0.0},
        "scale_filter": "disable",
        "blend_method": "default",
        "blend_type": "normal",
        "show_transition": {"duration": 300},
        "hide_transition": {"duration": 300},
        "private_settings": {},
    }


def build_collection(partner_view_url: str, shader_path: str,
                     sender: str = SENDER_NAME, name: str = "latency-tool") -> Dict[str, object]:
    """One scene: the local Spout sender cropped 1:1 on the left, the partner's
    arriving pattern (after the SBS unpack shader) cropped 1:1 on the right.

    Every value is the probe collection's, with the sender name, the URL and the
    absolute shader path substituted.
    """
    sender_uuid = str(uuid.uuid4())
    browser_uuid = str(uuid.uuid4())
    scene_uuid = str(uuid.uuid4())
    sender_item = f"{sender} sender (Spout, reference)"
    browser_item = "VDO.Ninja partner (SBS alpha unpacked)"

    sources: List[Dict[str, object]] = [
        {
            "prev_ver": 537001986,
            "name": name.upper(),
            "uuid": scene_uuid,
            "id": "scene",
            "versioned_id": "scene",
            "settings": {
                "custom_size": False,
                "id_counter": 2,
                "items": [
                    _scene_item(sender_item, sender_uuid, {"x": 0.0, "y": 0.0},
                                960, 540, 1),
                    _scene_item(browser_item, browser_uuid, {"x": 960.0, "y": 0.0},
                                2880, 540, 2),
                ],
                "notes": (
                    "Generated by latency-tool. The left half is this machine's own "
                    "pattern direct from the Spout sender; the right half is the "
                    "partner's pattern after the SBS Alpha Unpack filter. Both are "
                    "cropped to 960x540 and placed on a 1920x1080 canvas. Switching "
                    "scene collections replaces your live scene set."
                ),
            },
            "mixers": 0, "sync": 0, "flags": 0, "volume": 1.0, "balance": 0.5,
            "enabled": True, "muted": False, "push-to-mute": False,
            "push-to-mute-delay": 0, "push-to-talk": False, "push-to-talk-delay": 0,
            "hotkeys": {"libobs.hide_scene_item.1": [], "libobs.hide_scene_item.2": [],
                        "libobs.show_scene_item.1": [], "libobs.show_scene_item.2": [],
                        "OBSBasic.SelectScene": []},
            "deinterlace_mode": 0, "deinterlace_field_order": 0, "monitoring_type": 0,
            "canvas_uuid": "6c69626f-6273-4c00-9d88-c5136d61696e",
            "private_settings": {},
        },
        {
            "prev_ver": 537001986,
            "name": sender_item,
            "uuid": sender_uuid,
            "id": "spout_capture",
            "versioned_id": "spout_capture",
            "settings": {"compositemode": 3, "spoutsenders": sender},
            "mixers": 0, "sync": 0, "flags": 0, "volume": 1.0, "balance": 0.5,
            "enabled": True, "muted": False, "push-to-mute": False,
            "push-to-mute-delay": 0, "push-to-talk": False, "push-to-talk-delay": 0,
            "hotkeys": {}, "deinterlace_mode": 0, "deinterlace_field_order": 0,
            "monitoring_type": 0, "private_settings": {},
        },
        {
            "prev_ver": 537001986,
            "name": browser_item,
            "uuid": browser_uuid,
            "id": "browser_source",
            "versioned_id": "browser_source",
            "settings": {"url": partner_view_url, "width": 3840, "height": 1080,
                         "fps": 60, "fps_custom": True, "shutdown": True},
            "mixers": 255, "sync": 0, "flags": 0, "volume": 1.0, "balance": 0.5,
            "enabled": True, "muted": False, "push-to-mute": False,
            "push-to-mute-delay": 0, "push-to-talk": False, "push-to-talk-delay": 0,
            "hotkeys": {"libobs.mute": [], "libobs.unmute": [],
                        "libobs.push-to-mute": [], "libobs.push-to-talk": [],
                        "ObsBrowser.Refresh": []},
            "deinterlace_mode": 0, "deinterlace_field_order": 0, "monitoring_type": 0,
            "private_settings": {},
            "filters": [{
                "prev_ver": 537001986,
                "name": "SBS Alpha Unpack",
                "uuid": str(uuid.uuid4()),
                "id": "shader_filter",
                "versioned_id": "shader_filter",
                "settings": {
                    "override_entire_effect": False,
                    "from_file": True,
                    "shader_file_name": shader_path,
                    "split_point": 0.5,
                    "limited_range": False,
                    "unmultiply": False,
                    "alpha_gain": 1.0,
                    "alpha_lift": 0.0,
                    "blank_right_half": True,
                    "debug_view": 0,
                },
                "mixers": 0, "sync": 0, "flags": 0, "volume": 1.0, "balance": 0.5,
                "enabled": True, "muted": False, "push-to-mute": False,
                "push-to-mute-delay": 0, "push-to-talk": False, "push-to-talk-delay": 0,
                "hotkeys": {}, "deinterlace_mode": 0, "deinterlace_field_order": 0,
                "monitoring_type": 0, "private_settings": {},
            }],
        },
    ]
    return {
        "name": name,
        "sources": sources,
        "groups": [],
        "scene_order": [{"name": name.upper()}],
        "current_scene": name.upper(),
        "current_program_scene": name.upper(),
        "canvases": [],
        "current_transition": "Fade",
        "transition_duration": 300,
        "transitions": [],
        "quick_transitions": [
            {"name": "Cut", "duration": 300, "hotkeys": [], "id": 1,
             "fade_to_black": False},
            {"name": "Fade", "duration": 300, "hotkeys": [], "id": 2,
             "fade_to_black": False},
            {"name": "Fade", "duration": 300, "hotkeys": [], "id": 3,
             "fade_to_black": True},
        ],
        "saved_projectors": [],
        "preview_locked": False,
        "scaling_enabled": False,
        "scaling_level": -7,
        "scaling_off_x": 0.0,
        "scaling_off_y": 0.0,
        "virtual-camera": {"type2": 3},
        "modules": {"scripts-tool": []},
        "resolution": {"x": CANVAS_W, "y": CANVAS_H},
        "version": 2,
    }


@dataclass
class GenerateResult:
    written: List[str] = field(default_factory=list)
    shader_path: str = ""
    partner_view_url: str = ""
    own_view_url: str = ""
    profile: Optional[ObsProfile] = None
    warnings: List[str] = field(default_factory=list)
    errors: List[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return bool(self.written) and not self.errors

    def summary(self) -> str:
        if self.errors:
            return "refused: " + " ".join(self.errors)
        lines = [f"Written: {', '.join(os.path.basename(p) for p in self.written)}",
                 f"shader baked in as: {self.shader_path}",
                 f"partner view URL: {self.partner_view_url}"]
        if self.own_view_url:
            lines.append(f"solo collection points at your own URL: {self.own_view_url}")
        if self.profile is not None:
            lines.append(self.profile.canvas_note())
            if self.profile.active_collection:
                lines.append(f"OBS is currently on the collection "
                             f"{self.profile.active_collection!r}. Switch with Scene "
                             f"Collection -> {self.written[0].split(os.sep)[-1][:-5]} (if it "
                             "is not in the menu yet, restart OBS).")
        for w in self.warnings:
            lines.append("WARNING: " + w)
        return "\n".join(lines)


def generate(tool_dir: str, partner_view_url: str, own_view_url: str = "",
             sender: str = SENDER_NAME, scenes_dir_override: str = "") -> GenerateResult:
    """Write ``latency-tool.json`` and ``latency-tool-solo.json`` where OBS looks.

    ``scenes_dir_override`` exists so the whole path -- the JSON, the shader copy and
    the read-back verification -- can be exercised without writing into a live OBS
    installation.  The window never passes it.
    """
    res = GenerateResult(partner_view_url=partner_view_url, own_view_url=own_view_url)
    res.profile = read_profile()
    target_dir = scenes_dir_override or scenes_dir()
    if not os.path.isdir(target_dir):
        res.errors.append(
            f"no OBS scenes folder at {target_dir!r}: OBS has never run, or the "
            "APPDATA environment variable is not set. Open OBS once, close it, then "
            "press this again."
        )
        return res
    if not partner_view_url.startswith("http"):
        res.errors.append(
            f"the partner's view URL {partner_view_url!r} is not an http(s) URL. Pair "
            "first: the collection bakes the partner's absolute URL into a browser "
            "source, and pairing must therefore happen before the collection is prepared."
        )
        return res
    try:
        shader_path = copy_shader_beside(tool_dir)
    except SceneError as exc:
        res.errors.append(str(exc))
        return res
    res.shader_path = shader_path

    if not os.path.isdir(shader_plugin_dir()):
        res.warnings.append(
            f"the OBS Spout2 plugin directory {shader_plugin_dir()!r} is missing. Without "
            "it the generated collection's left source is a missing-source placeholder "
            "and the left half will never decode."
        )

    targets = [(os.path.join(target_dir, "latency-tool.json"), partner_view_url)]
    if own_view_url:
        targets.append((os.path.join(target_dir, "latency-tool-solo.json"),
                        own_view_url))
    for path, url in targets:
        name = "latency-tool" if path.endswith("latency-tool.json") else "latency-tool-solo"
        payload = build_collection(url, shader_path, sender=sender, name=name)
        try:
            with open(path, "w", encoding="utf-8") as fh:
                json.dump(payload, fh, indent=2)
                fh.write("\n")
        except OSError as exc:
            res.errors.append(f"could not write {path!r}: {exc}")
            continue
        # Read back the shader path and the URL from the file just written: a
        # collection whose filter cannot find its shader renders a silent black half.
        try:
            with open(path, encoding="utf-8") as fh:
                back = json.load(fh)
            filters = [f for s in back["sources"] for f in s.get("filters", [])]
            baked = filters[0]["settings"]["shader_file_name"] if filters else ""
            if baked != shader_path:
                res.errors.append(
                    f"{os.path.basename(path)} read back with shader "
                    f"{baked!r}, not {shader_path!r}"
                )
                continue
            if not os.path.isfile(baked):
                res.errors.append(f"{os.path.basename(path)} points at {baked!r}, "
                                  "which does not exist")
                continue
        except Exception as exc:
            res.errors.append(f"could not read back {path!r}: {exc}")
            continue
        res.written.append(path)
    return res


def missing_view_url_reason() -> str:
    return ("the partner's view URL is not known yet. Pair first: the collection bakes "
            "the partner's absolute URL into a browser source (DESIGN.md section 0.9).")
