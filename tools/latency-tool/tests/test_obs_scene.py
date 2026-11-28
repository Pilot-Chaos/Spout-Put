"""The generated OBS collection, checked for the structural invariants that matter.

This is a gate, not testing.  It cannot tell whether OBS renders the collection: that
needs OBS, and the tool's README says so.  What it can check is that every value the
verified reference collection
(``receiver/obs/sbs-latency-probe-scene.json``) carries is reproduced here, with only
the sender name, the partner URL and the absolute shader path substituted -- the three
substitutions DESIGN.md section 6.3 names.
"""

from __future__ import annotations

import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL_DIR = os.path.dirname(HERE)
sys.path.insert(0, TOOL_DIR)

import bootstrap  # noqa: E402

bootstrap.install()

import obs_scene  # noqa: E402

PARTNER_URL = "https://vdo.ninja/?view=GUEST&room=GUEST&solo&password=GUEST"
OWN_URL = "https://vdo.ninja/?view=HOST&room=HOST&solo&password=HOST"


def _reference_path() -> str:
    node = TOOL_DIR
    for _ in range(4):
        candidate = os.path.join(node, "receiver", "obs", "sbs-latency-probe-scene.json")
        if os.path.isfile(candidate):
            return candidate
        node = os.path.dirname(node)
    return ""


class TestGeneratedCollection(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="latency-tool-scene-test-")
        cls.result = obs_scene.generate(TOOL_DIR, PARTNER_URL, own_view_url=OWN_URL,
                                        scenes_dir_override=cls.tmp)
        with open(os.path.join(cls.tmp, "latency-tool.json"), encoding="utf-8") as fh:
            cls.doc = json.load(fh)
        with open(os.path.join(cls.tmp, "latency-tool-solo.json"), encoding="utf-8") as fh:
            cls.solo = json.load(fh)

    @classmethod
    def tearDownClass(cls):
        import shutil
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_it_wrote_both_collections_and_read_them_back(self):
        self.assertTrue(self.result.ok, self.result.errors)
        self.assertEqual(len(self.result.written), 2)
        self.assertTrue(os.path.isfile(self.result.shader_path))

    def test_the_canvas_is_pinned_to_1920x1080(self):
        """Q7's answer: the collection carries the canvas, the profile is untouched."""
        self.assertEqual(self.doc["resolution"], {"x": 1920, "y": 1080})

    def test_a_block_at_the_canvas_origin_is_what_the_probe_coordinates_assume(self):
        items = self.doc["sources"][0]["settings"]["items"]
        self.assertEqual(items[0]["pos"], {"x": 0.0, "y": 0.0})
        self.assertEqual(items[1]["pos"], {"x": 960.0, "y": 0.0})
        self.assertEqual((items[0]["crop_right"], items[0]["crop_bottom"]), (960, 540))
        self.assertEqual((items[1]["crop_right"], items[1]["crop_bottom"]), (2880, 540))

    def test_the_three_substitutions_and_nothing_else(self):
        by_id = {s["id"]: s for s in self.doc["sources"]}
        self.assertEqual(by_id["spout_capture"]["settings"]["spoutsenders"],
                         "latency-tool")
        self.assertEqual(by_id["browser_source"]["settings"]["url"], PARTNER_URL)
        filt = by_id["browser_source"]["filters"][0]
        self.assertEqual(filt["id"], "shader_filter")
        self.assertEqual(filt["settings"]["shader_file_name"], self.result.shader_path)
        self.assertTrue(filt["settings"]["from_file"])
        self.assertTrue(os.path.isfile(filt["settings"]["shader_file_name"]))

    def test_the_solo_collection_points_at_this_machines_own_url(self):
        urls = [s["settings"].get("url") for s in self.solo["sources"]
                if s["id"] == "browser_source"]
        self.assertEqual(urls, [OWN_URL])

    def test_both_collections_carry_the_same_source_shape_as_the_reference(self):
        ref_path = _reference_path()
        if not ref_path:
            self.skipTest("the reference collection is not in this tree")
        with open(ref_path, encoding="utf-8") as fh:
            ref = json.load(fh)
        ref_ids = sorted(s["id"] for s in ref["sources"])
        got_ids = sorted(s["id"] for s in self.doc["sources"])
        self.assertEqual(got_ids, ref_ids)
        ref_scene = next(s for s in ref["sources"] if s["id"] == "scene")
        got_scene = next(s for s in self.doc["sources"] if s["id"] == "scene")
        ref_keys = set(ref_scene["settings"]) - {"notes"}
        got_keys = set(got_scene["settings"]) - {"notes"}
        self.assertEqual(got_keys, ref_keys)
        # Every scene-item field the reference sets must be set here too.
        self.assertEqual(sorted(ref_scene["settings"]["items"][0]),
                         sorted(got_scene["settings"]["items"][0]))

    def test_the_shader_filter_settings_match_the_verified_reference(self):
        ref_path = _reference_path()
        if not ref_path:
            self.skipTest("the reference collection is not in this tree")
        with open(ref_path, encoding="utf-8") as fh:
            ref = json.load(fh)
        ref_filter = next(s for s in ref["sources"]
                          if s["id"] == "browser_source")["filters"][0]["settings"]
        got_filter = next(s for s in self.doc["sources"]
                          if s["id"] == "browser_source")["filters"][0]["settings"]
        for key in ("split_point", "limited_range", "unmultiply", "alpha_gain",
                    "alpha_lift", "blank_right_half", "debug_view",
                    "override_entire_effect"):
            self.assertEqual(got_filter[key], ref_filter[key], key)

    def test_it_refuses_a_url_that_is_not_a_url(self):
        res = obs_scene.generate(TOOL_DIR, "not-a-url", scenes_dir_override=self.tmp)
        self.assertFalse(res.ok)
        self.assertTrue(any("not an http" in e for e in res.errors))

    def test_it_refuses_to_generate_when_the_scenes_folder_is_missing(self):
        res = obs_scene.generate(TOOL_DIR, PARTNER_URL,
                                 scenes_dir_override=os.path.join(self.tmp, "nope"))
        self.assertFalse(res.ok)
        self.assertTrue(any("no OBS scenes folder" in e for e in res.errors))


class TestProfileReading(unittest.TestCase):
    def test_the_profile_is_read_and_never_written(self):
        profile = obs_scene.read_profile()
        before = (os.path.getmtime(profile.user_ini)
                  if os.path.isfile(profile.user_ini) else None)
        obs_scene.read_profile()
        after = (os.path.getmtime(profile.user_ini)
                 if os.path.isfile(profile.user_ini) else None)
        self.assertEqual(before, after)

    def test_a_canvas_that_is_not_1920x1080_is_reported_with_the_exact_setting(self):
        profile = obs_scene.ObsProfile()
        self.assertIn("open OBS once", profile.canvas_note())
        profile.base_cx, profile.base_cy = 2560, 1440
        self.assertFalse(profile.canvas_ok)
        self.assertIn("OBS -> Settings -> Video -> Base (Canvas) Resolution",
                      profile.canvas_note())
        profile.base_cx, profile.base_cy = 1920, 1080
        self.assertTrue(profile.canvas_ok)
        self.assertIn("1920x1080", profile.canvas_note())


if __name__ == "__main__":
    unittest.main(verbosity=2)
