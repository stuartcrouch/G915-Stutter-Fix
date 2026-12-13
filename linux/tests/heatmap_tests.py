#!/usr/bin/env python3
"""Unit tests for the Linux heatmap tool."""

from __future__ import annotations

import base64
import json
import sys
import tempfile
import threading
import time
import unittest
import urllib.request
from collections import Counter
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent / "tools"
ASSETS = Path(__file__).resolve().parents[2] / "KeyboardHeatmap" / "Assets"
sys.path.insert(0, str(TOOLS))

import g915heatmap as heatmap  # noqa: E402

PNG = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="
)

SAMPLE = [
    "2026-12-12T17:15:51+0000 monolith g915fix[1]: g915fix: info: filtered 20 event(s) in the last minute: N 4, RIGHTSHIFT 2, SPACE 14",
    "2026-12-12T17:16:51+0000 monolith g915fix[1]: g915fix: info: filtered 4 event(s) in the last minute: A 2, RIGHTSHIFT 2",
    "2026-12-13T09:00:00+0000 monolith g915fix[1]: g915fix: info: filtered 3 event(s) in the last minute: SPACE 3",
]


class HeatmapTests(unittest.TestCase):
    def test_summary_parsing(self):
        counts, daily, dates, summary_lines = heatmap.parse_lines(SAMPLE)
        self.assertEqual(summary_lines, 3)
        self.assertEqual(counts["SPACE"], 17)
        self.assertEqual(counts["RIGHTSHIFT"], 4)
        self.assertEqual(counts["N"], 4)
        self.assertEqual(counts["A"], 2)
        self.assertEqual(sum(counts.values()), 27)
        self.assertEqual(daily["2026-12-12"], 24)
        self.assertEqual(daily["2026-12-13"], 3)
        self.assertEqual(sorted(dates), ["2026-12-12", "2026-12-12", "2026-12-13"])

    def test_summary_without_timestamp(self):
        counts, daily, dates, summary_lines = heatmap.parse_lines(
            ["g915fix: info: filtered 5 event(s) in the last minute: SPACE 5"]
        )
        self.assertEqual(summary_lines, 1)
        self.assertEqual(counts["SPACE"], 5)
        self.assertEqual(dict(daily), {})
        self.assertEqual(dates, [])

    def test_no_summaries(self):
        counts, daily, dates, summary_lines = heatmap.parse_lines(
            ["g915fix: info: grabbed /dev/input/event2", "random text"]
        )
        self.assertEqual(summary_lines, 0)
        self.assertEqual(sum(counts.values()), 0)
        self.assertEqual(dict(daily), {})
        self.assertEqual(dates, [])

    def test_linux_to_photo_names(self):
        keymap = heatmap.load_keymap(ASSETS / "G915X.keymap.json")
        index = heatmap.keymap_index(keymap)
        expected = {
            "SPACE": "Space",
            "RIGHTSHIFT": "RShift",
            "LEFTSHIFT": "LShift",
            "1": "D1",
            "0": "D0",
            "KP1": "Numpad1",
            "KPENTER": "NumpadEnter",
            "ESC": "Escape",
            "LEFTCTRL": "LControl",
            "LEFTMETA": "LWin",
            "SYSRQ": "PrintScreen",
            "APOSTROPHE": "OemQuote",
            "SLASH": "OemQuestion",
            "PLAYPAUSE": "MediaPlayPause",
            "F13": "G1",
            "KEY_SPACE": "Space",
        }
        for linux_name, photo_name in expected.items():
            entry = heatmap.map_key_name(linux_name, index)
            self.assertIsNotNone(entry, linux_name)
            self.assertEqual(entry["name"], photo_name, linux_name)

        self.assertIsNone(heatmap.map_key_name("RIGHTMETA", index))
        self.assertIsNone(heatmap.map_key_name("VOLUMEUP", index))

    def test_render_contains_overlays_and_unmapped_note(self):
        keymap = {
            "imageWidth": 100,
            "imageHeight": 100,
            "keys": [
                {"name": "Space", "x": 0, "y": 0, "width": 10, "height": 10,
                 "labelX": 5, "labelY": 5},
                {"name": "A", "x": 10, "y": 0, "width": 10, "height": 10,
                 "labelX": 15, "labelY": 5},
                {"name": "B", "x": 20, "y": 0, "width": 10, "height": 10,
                 "labelX": 25, "labelY": 5},
            ],
        }
        report = heatmap.Report(
            title="Test heatmap",
            counts=Counter({"SPACE": 17, "A": 2, "RIGHTMETA": 1}),
            daily=Counter({"2026-12-12": 19}),
            dates=["2026-12-12"],
            keymap=keymap,
            photo=PNG,
            source="unit test",
            summary_lines=1,
            mapped=Counter({"Space": 17, "A": 2}),
            unmapped=Counter({"RIGHTMETA": 1}),
            per_key_photo={"SPACE": "Space", "A": "A"},
        )
        document = heatmap.render_html(report)
        self.assertIn('data-key="Space" data-count="17"', document)
        self.assertIn('data-key="A" data-count="2"', document)
        self.assertIn('data-key="B" data-count="0"', document)
        self.assertIn("not on photo", document)
        self.assertIn("RIGHTMETA", document)
        self.assertIn("<svg", document)
        self.assertIn("2026-12-12", document)

    def test_empty_report_still_renders_a_photo(self):
        keymap = {
            "imageWidth": 100,
            "imageHeight": 100,
            "keys": [
                {"name": "Space", "x": 0, "y": 0, "width": 10, "height": 10,
                 "labelX": 5, "labelY": 5},
            ],
        }
        report = heatmap.Report(
            title="Empty",
            counts=Counter(),
            daily=Counter(),
            dates=[],
            keymap=keymap,
            photo=PNG,
            source="unit test",
            summary_lines=0,
            mapped=Counter(),
            unmapped=Counter(),
            per_key_photo={},
        )
        document = heatmap.render_html(report)
        self.assertIn("summary lines", document.lower())
        self.assertIn('data-key="Space" data-count="0"', document)
        self.assertNotIn("not on photo", document)


    def _live_keymap(self):
        return {
            "imageWidth": 100,
            "imageHeight": 100,
            "keys": [
                {"name": "Space", "x": 0, "y": 0, "width": 10, "height": 10,
                 "labelX": 5, "labelY": 5},
                {"name": "A", "x": 10, "y": 0, "width": 10, "height": 10,
                 "labelX": 15, "labelY": 5},
            ],
        }

    def _stats(self):
        now = time.time()
        return {
            "version": "1.2.0",
            "mode": "BlockRepress",
            "threshold_ms": 28.0,
            "started": now - 90,
            "updated": now,
            "total": 4,
            "keys": {"SPACE": 2, "A": 1, "RIGHTMETA": 1},
            "last": {"key": "SPACE", "action": "filtered", "time": now - 2},
        }

    def test_stats_payload_maps_linux_keys(self):
        keymap = self._live_keymap()
        index = heatmap.keymap_index(keymap)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "stats.json"
            path.write_text(json.dumps(self._stats()), encoding="utf-8")
            payload = heatmap.stats_payload(path, index)

        self.assertTrue(payload["ok"])
        self.assertEqual(payload["total"], 4)
        self.assertEqual(payload["keys"]["Space"], 2)
        self.assertEqual(payload["keys"]["A"], 1)
        self.assertEqual(payload["unmapped"]["RIGHTMETA"], 1)
        self.assertEqual(payload["last"]["key"], "SPACE")
        self.assertEqual(payload["last"]["photo"], "Space")
        self.assertFalse(payload["stale"])

    def test_stats_payload_missing(self):
        keymap = self._live_keymap()
        index = heatmap.keymap_index(keymap)
        with tempfile.TemporaryDirectory() as directory:
            payload = heatmap.stats_payload(Path(directory) / "missing.json", index)
        self.assertFalse(payload["ok"])
        self.assertTrue(payload["missing"])
        self.assertIn("stats_file", payload["hint"])

    def test_live_html(self):
        page = heatmap.render_live_html(self._live_keymap())
        self.assertIn("/api/stats", page)
        self.assertIn("/photo.png", page)
        self.assertIn("KEYMAP", page)
        self.assertIn("Space", page)
        self.assertIn("setInterval(refresh, 500)", page)

    def test_live_server(self):
        keymap = self._live_keymap()
        with tempfile.TemporaryDirectory() as directory:
            stats_path = Path(directory) / "stats.json"
            stats_path.write_text(json.dumps(self._stats()), encoding="utf-8")
            server = heatmap.create_server("127.0.0.1", 0, keymap, PNG, stats_path)
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                base = f"http://127.0.0.1:{server.server_port}"
                with urllib.request.urlopen(base + "/api/stats", timeout=5) as response:
                    payload = json.load(response)
                self.assertTrue(payload["ok"])
                self.assertEqual(payload["keys"]["Space"], 2)
                with urllib.request.urlopen(base + "/", timeout=5) as response:
                    page = response.read().decode("utf-8")
                self.assertIn("G915X live stutter heatmap", page)
                with urllib.request.urlopen(base + "/photo.png", timeout=5) as response:
                    self.assertEqual(response.read(), PNG)
            finally:
                server.shutdown()
                server.server_close()
                thread.join(timeout=5)

if __name__ == "__main__":
    unittest.main(verbosity=2)
