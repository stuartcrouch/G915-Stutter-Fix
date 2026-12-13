#!/usr/bin/env python3
"""Render a G915X keyboard stutter heatmap from the g915fix journal.

The Windows KeyboardHeatmap.exe parses a per-event log. The Linux daemon already
writes a once-a-minute summary at the info level:

    g915fix: info: filtered 20 event(s) in the last minute: N 4, RIGHTSHIFT 2, SPACE 14

This tool reads those summaries (from journalctl or a saved file), overlays the
per-key counts on the G915X photo/keymap that ships with the Windows heatmap,
and writes a self-contained HTML report.

Only the Python 3 standard library is used. The photo and key map come from
KeyboardHeatmap/Assets in the repository; point --assets elsewhere if needed.
"""

from __future__ import annotations

import argparse
import base64
import html
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import webbrowser
from collections import Counter
from dataclasses import dataclass
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Counter as CounterType
from typing import Dict, Iterable, List, Optional, Tuple

SUMMARY_RE = re.compile(r"filtered\s+(\d+)\s+event\(s\)\s+in the last minute:\s*(.*)")
ITEM_RE = re.compile(r"([A-Za-z0-9_]+)\s+(\d+)")
DATE_RE = re.compile(r"^(\d{4}-\d{2}-\d{2})T")

# Ember ramp copied from KeyboardHeatmap/HeatmapGenerator.cs (light-mode photo
# ramp: fill, text, border). The photo is a light product shot, so the light
# ramp is the readable one regardless of the page's dark theme.
RAMP = [
    ("#FFE7A8", "#6E3B0B", "#F3CB6E"),
    ("#FFC04F", "#6E3B0B", "#F0A02E"),
    ("#F8843C", "#431A04", "#D2641F"),
    ("#E0431F", "#FFFFFF", "#B0300F"),
    ("#A81457", "#FFFFFF", "#7E0E3F"),
]

# Linux input-event-codes names (as printed by keycode_name) -> the names used
# by G915X.keymap.json. Keys not listed here are looked up directly, so letters,
# digits, F1-F12, arrows and most navigation keys need no entry.
ALIASES = {
    "esc": "escape",
    "1": "d1",
    "2": "d2",
    "3": "d3",
    "4": "d4",
    "5": "d5",
    "6": "d6",
    "7": "d7",
    "8": "d8",
    "9": "d9",
    "0": "d0",
    "minus": "oemminus",
    "equal": "oemplus",
    "backspace": "backspace",
    "insert": "insert",
    "home": "home",
    "pageup": "pageup",
    "numlock": "numlock",
    "kpslash": "numpaddivide",
    "kpasterisk": "numpadmultiply",
    "kpminus": "numpadsubtract",
    "tab": "tab",
    "leftbrace": "oemopenbracket",
    "rightbrace": "oemclosebracket",
    "backslash": "oembackslash",
    "delete": "delete",
    "end": "end",
    "pagedown": "pagedown",
    "kp7": "numpad7",
    "kp8": "numpad8",
    "kp9": "numpad9",
    "capslock": "capslock",
    "semicolon": "oemsemicolon",
    "apostrophe": "oemquote",
    "enter": "enter",
    "kp4": "numpad4",
    "kp5": "numpad5",
    "kp6": "numpad6",
    "kpplus": "numpadadd",
    "leftshift": "lshift",
    "comma": "oemcomma",
    "dot": "oemperiod",
    "slash": "oemquestion",
    "rightshift": "rshift",
    "up": "up",
    "kp1": "numpad1",
    "kp2": "numpad2",
    "kp3": "numpad3",
    "kp0": "numpad0",
    "kpdot": "numpaddecimal",
    "kpenter": "numpadenter",
    "leftctrl": "lcontrol",
    "leftmeta": "lwin",
    "leftalt": "lalt",
    "space": "space",
    "rightalt": "ralt",
    "rightctrl": "rcontrol",
    "left": "left",
    "down": "down",
    "right": "right",
    "grave": "grave",
    "sysrq": "printscreen",
    "scrolllock": "scrolllock",
    "pause": "pause",
    "compose": "apps",
    "menu": "apps",
    "previoussong": "mediaprevtrack",
    "playpause": "mediaplaypause",
    "nextsong": "medianexttrack",
    "mute": "volumemute",
    # The G-keys usually arrive as F13-F21 in software mode. The photo has
    # G1-G9, so this is a best-effort label rather than a certain mapping.
    "f13": "g1",
    "f14": "g2",
    "f15": "g3",
    "f16": "g4",
    "f17": "g5",
    "f18": "g6",
    "f19": "g7",
    "f20": "g8",
    "f21": "g9",
}


@dataclass
class Report:
    title: str
    counts: CounterType[str]
    daily: CounterType[str]
    dates: List[str]
    keymap: dict
    photo: bytes
    source: str
    summary_lines: int
    mapped: CounterType[str]
    unmapped: CounterType[str]
    per_key_photo: Dict[str, str]


def e(value: object) -> str:
    return html.escape(str(value))


def default_assets() -> Path:
    repo = Path(__file__).resolve().parents[2]
    candidates = [
        repo / "KeyboardHeatmap" / "Assets",
        Path.cwd() / "KeyboardHeatmap" / "Assets",
        Path("/usr/local/share/g915fix/heatmap"),
    ]
    for candidate in candidates:
        if (candidate / "G915X.png").is_file():
            return candidate
    return candidates[0]


def load_keymap(path: Path) -> dict:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise SystemExit(f"g915heatmap: cannot read {path}: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise SystemExit(f"g915heatmap: {path} is not valid JSON: {exc}") from exc

    if not data.get("keys") or not data.get("imageWidth") or not data.get("imageHeight"):
        raise SystemExit(f"g915heatmap: {path} is missing keys/imageWidth/imageHeight")
    return data


def keymap_index(keymap: dict) -> Dict[str, dict]:
    return {str(key["name"]).lower(): key for key in keymap["keys"]}


def map_key_name(linux_name: str, index: Dict[str, dict]) -> Optional[dict]:
    lowered = linux_name.lower()
    if lowered.startswith("key_"):
        lowered = lowered[4:]
    target = ALIASES.get(lowered, lowered)
    return index.get(target)


def parse_lines(lines: Iterable[str]) -> Tuple[CounterType[str], CounterType[str], List[str], int]:
    counts: CounterType[str] = Counter()
    daily: CounterType[str] = Counter()
    dates: List[str] = []
    summary_lines = 0

    for line in lines:
        match = SUMMARY_RE.search(line)
        if not match:
            continue

        items = ITEM_RE.findall(match.group(2))
        if not items:
            continue
        summary_lines += 1

        date_match = DATE_RE.match(line.lstrip())
        day = date_match.group(1) if date_match else None

        for name, value in items:
            count = int(value)
            counts[name] += count
            if day:
                daily[day] += count
        if day:
            dates.append(day)

    return counts, daily, dates, summary_lines


def read_journal(unit: str, user: bool, since: Optional[str],
                 until: Optional[str]) -> Tuple[List[str], str]:
    command = ["journalctl"]
    if user:
        command.append("--user")
    command += ["-u", unit, "--no-pager", "-o", "short-iso"]
    if since:
        command += ["--since", since]
    if until:
        command += ["--until", until]

    try:
        process = subprocess.run(command, text=True, capture_output=True, check=False)
    except FileNotFoundError as exc:
        raise SystemExit(
            "g915heatmap: journalctl not found; save the journal and use --log FILE"
        ) from exc

    if process.returncode != 0:
        message = (process.stderr or process.stdout).strip()
        raise SystemExit(f"g915heatmap: journalctl failed: {message or 'unknown error'}")

    return process.stdout.splitlines(), " ".join(command)


def read_log(path: Path) -> Tuple[List[str], str]:
    try:
        return path.read_text(encoding="utf-8", errors="replace").splitlines(), str(path)
    except OSError as exc:
        raise SystemExit(f"g915heatmap: cannot read {path}: {exc}") from exc


def ramp_colors(ratio: float) -> Tuple[str, str, str]:
    index = min(len(RAMP) - 1, max(0, int(ratio * len(RAMP))))
    return RAMP[index]


STYLE = """<style>
:root { color-scheme: dark; }
* { box-sizing: border-box; }
body {
  margin: 0; background: #14110e; color: #f2e8d8;
  font: 15px/1.5 system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
}
.wrap { max-width: 1440px; margin: 0 auto; padding: 32px 24px 64px; }
h1 { margin: 0 0 6px; font-size: clamp(24px, 3vw, 38px); letter-spacing: -.02em; }
h2 { margin: 38px 0 14px; font-size: 20px; color: #ffd9a0; }
.sub { margin: 0; color: #b9a98f; }
.stats { display: grid; grid-template-columns: repeat(auto-fit, minmax(170px, 1fr)); gap: 12px; margin: 24px 0 8px; }
.stat { background: #211b15; border: 1px solid #3b2d20; border-radius: 12px; padding: 14px 16px; }
.stat-val { font-size: 24px; font-weight: 750; color: #ffd9a0; overflow-wrap: anywhere; }
.stat-lbl { font-size: 12px; text-transform: uppercase; letter-spacing: .08em; color: #a8957a; margin-top: 2px; }
.note { background: #2a2118; border-left: 4px solid #e0872c; padding: 12px 16px; border-radius: 8px; color: #f1d7b4; }
.photo-controls { display: flex; gap: 8px; align-items: center; margin: 0 0 10px; }
.photo-controls button { background: #2a2118; color: #f2e8d8; border: 1px solid #4a3826; border-radius: 7px; padding: 5px 11px; font: inherit; cursor: pointer; }
.photo-controls button:hover { border-color: #e0872c; }
#pz-label { min-width: 42px; text-align: center; color: #b9a98f; font-variant-numeric: tabular-nums; }
.photo-wrap { background: #0b0907; border: 1px solid #33281d; border-radius: 14px; padding: 10px; overflow: auto; }
#photo-svg { display: block; width: 100%; height: auto; margin: 0 auto; }
.pkey text { font-family: "Segoe UI", system-ui, sans-serif; font-weight: 800; text-anchor: middle; dominant-baseline: central; paint-order: stroke; stroke: rgba(255,255,255,.35); stroke-width: 2px; }
.pkey:hover rect { stroke: #fff !important; }
.daily { display: grid; gap: 6px; }
.day-row { display: grid; grid-template-columns: 110px 1fr 64px; gap: 12px; align-items: center; font-size: 13px; }
.day-label { color: #b9a98f; font-variant-numeric: tabular-nums; }
.day-bar-wrap { height: 16px; background: #211b15; border-radius: 5px; overflow: hidden; }
.day-bar { height: 100%; border-radius: 5px; min-width: 2px; }
.day-count { text-align: right; font-variant-numeric: tabular-nums; color: #ffd9a0; }
table { width: 100%; border-collapse: collapse; font-size: 14px; }
th, td { text-align: left; padding: 8px 10px; border-bottom: 1px solid #2b2219; }
th { color: #a8957a; font-size: 12px; text-transform: uppercase; letter-spacing: .07em; }
td.num, th.num { text-align: right; font-variant-numeric: tabular-nums; }
tr:hover td { background: #1d1813; }
.badge { display: inline-block; padding: 1px 7px; border-radius: 9px; background: #2e2318; color: #c7ae87; font-size: 12px; }
.badge.off { background: #3a1f19; color: #f0a58f; }
footer { margin-top: 44px; color: #7e6f5c; font-size: 12px; }
code { background: #211b15; border-radius: 4px; padding: 1px 5px; }
@media (max-width: 700px) { .day-row { grid-template-columns: 86px 1fr 48px; } .wrap { padding: 20px 12px 48px; } }
</style>"""


def render_html(report: Report) -> str:
    total = sum(report.counts.values())
    max_count = max(report.mapped.values(), default=0)
    busiest = report.counts.most_common(1)
    busiest_text = f"{busiest[0][0]} ({busiest[0][1]})" if busiest else "—"
    first_day = min(report.dates) if report.dates else None
    last_day = max(report.dates) if report.dates else None
    period = f"{first_day} → {last_day}" if first_day else "no timestamps"
    photo = base64.b64encode(report.photo).decode("ascii")
    width = int(report.keymap["imageWidth"])
    height = int(report.keymap["imageHeight"])
    single_day = bool(report.dates) and first_day == last_day

    parts: List[str] = []
    add = parts.append

    add("<!doctype html>")
    add('<html lang="en"><head><meta charset="utf-8">')
    add(f"<title>{e(report.title)}</title>")
    add('<meta name="viewport" content="width=device-width, initial-scale=1">')
    add(STYLE)
    add('</head><body><div class="wrap">')

    add(f"<h1>{e(report.title)}</h1>")
    add(f'<p class="sub">g915fix · {e(report.source)} · generated {e(datetime.now().strftime("%Y-%m-%d %H:%M"))}</p>')

    add('<div class="stats">')
    for value, label in [
        (f"{total:,}", "filtered events"),
        (f"{len(report.counts):,}", "keys affected"),
        (busiest_text, "busiest key"),
        (period, "captured period"),
    ]:
        add(f'<div class="stat"><div class="stat-val">{e(value)}</div><div class="stat-lbl">{e(label)}</div></div>')
    add("</div>")

    if report.summary_lines == 0:
        add('<p class="note">No <code>filtered ... in the last minute</code> summaries were found. '
            'The service writes one only when it filters something, at <code>log_level = info</code> '
            'or <code>debug</code>. Try <code>journalctl -u g915fix -n 20</code> and then '
            '<code>sudo systemctl restart g915fix</code> if you change the config.</p>')
    elif total == 0:
        add('<p class="note">The summaries were found, but no filtered events were counted. '
            'That is a good sign: nothing needed filtering in this period.</p>')

    add('<h2>G915X photo</h2>')
    add('<p class="sub">Color intensity = filtered event count. Hover a key for its count.</p>')
    add('<div class="photo-controls">'
        '<button type="button" id="pz-out" title="Zoom out">&minus;</button>'
        '<span id="pz-label">100%</span>'
        '<button type="button" id="pz-in" title="Zoom in">+</button>'
        '<button type="button" id="pz-reset" title="Fit to page">Fit</button>'
        '</div>')
    add('<div class="photo-wrap">')
    add(f'<svg id="photo-svg" viewBox="0 0 {width} {height}" role="img" '
        f'aria-label="{e(report.title)}">')
    add(f'<image href="data:image/png;base64,{photo}" x="0" y="0" width="{width}" height="{height}"/>')

    for key in report.keymap["keys"]:
        name = str(key["name"])
        count = int(report.mapped.get(name, 0))
        x = int(key["x"])
        y = int(key["y"])
        box_width = int(key["width"])
        box_height = int(key["height"])
        label_x = int(key.get("labelX") or x + box_width / 2)
        label_y = int(key.get("labelY") or y + box_height / 2)
        plural = "" if count == 1 else "s"

        add(f'<g class="pkey" data-key="{e(name)}" data-count="{count}">')
        add(f"<title>{e(name)}: {count} filtered event{plural}</title>")
        if count > 0 and max_count > 0:
            fill, text_color, border = ramp_colors(count / max_count)
            add(f'<rect x="{x}" y="{y}" width="{box_width}" height="{box_height}" rx="8" '
                f'fill="{fill}" fill-opacity="0.62" stroke="{border}" stroke-width="3"/>')
            add(f'<text x="{label_x}" y="{label_y}" style="fill:{text_color};font-size:42px">{count}</text>')
        else:
            add(f'<rect x="{x}" y="{y}" width="{box_width}" height="{box_height}" '
                'fill="#000" fill-opacity="0"/>')
        add("</g>")

    add("</svg></div>")

    if report.daily:
        add('<h2>Filtered events per day</h2>')
        if single_day:
            add('<p class="sub">Only one day is present in the captured journal.</p>')
        add('<div class="daily">')
        max_day = max(report.daily.values())
        for day in sorted(report.daily, reverse=True):
            count = report.daily[day]
            ratio = count / max_day if max_day else 0
            if ratio <= 0.34:
                bar = "linear-gradient(90deg,#2e7d4f,#54b87a)"
            elif ratio <= 0.67:
                bar = "linear-gradient(90deg,#a88419,#e6c34a)"
            else:
                bar = "linear-gradient(90deg,#a3281f,#e0543f)"
            add(f'<div class="day-row" title="{e(day)}: {count} filtered event{"" if count == 1 else "s"}">'
                f'<span class="day-label">{e(day)}</span>'
                f'<div class="day-bar-wrap"><div class="day-bar" style="width:{ratio * 100:.1f}%;background:{bar}"></div></div>'
                f'<span class="day-count">{count:,}</span></div>')
        add("</div>")

    add('<h2>Per-key counts</h2>')
    if total == 0:
        add('<p class="sub">Nothing to list.</p>')
    else:
        add('<table><thead><tr><th>Linux key</th><th>Photo key</th><th class="num">Count</th>'
            '<th class="num">Share</th></tr></thead><tbody>')
        for name, count in report.counts.most_common():
            photo_name = report.per_key_photo.get(name)
            badge = f'<span class="badge">{e(photo_name)}</span>' if photo_name else '<span class="badge off">not on photo</span>'
            share = (count / total * 100) if total else 0
            add(f'<tr><td><code>{e(name)}</code></td><td>{badge}</td>'
                f'<td class="num">{count:,}</td><td class="num">{share:.1f}%</td></tr>')
        add("</tbody></table>")

    if report.unmapped:
        add('<p class="sub">Keys marked <span class="badge off">not on photo</span> still count toward the totals; '
            'they are simply not drawn on the G915X image (media keys, right Meta, or other devices).</p>')

    add("<footer>Generated by <code>linux/tools/g915heatmap.py</code> from g915fix summary lines. "
        "The photo and key boxes come from <code>KeyboardHeatmap/Assets</code>.</footer>")
    add("</div>")

    add("""<script>
(function() {
  var svg = document.getElementById('photo-svg');
  var label = document.getElementById('pz-label');
  if (!svg || !label) return;
  var pct = 100;
  function apply() { svg.style.width = pct + '%'; label.textContent = Math.round(pct) + '%'; }
  document.getElementById('pz-in').addEventListener('click', function() { pct = Math.min(400, pct * 1.25); apply(); });
  document.getElementById('pz-out').addEventListener('click', function() { pct = Math.max(50, pct / 1.25); apply(); });
  document.getElementById('pz-reset').addEventListener('click', function() { pct = 100; apply(); });
  apply();
})();
</script></body></html>""")

    return "".join(parts)


def load_assets(assets_arg: Optional[str]) -> Tuple[Path, Path]:
    assets = Path(assets_arg).expanduser() if assets_arg else default_assets()
    photo_path = assets / "G915X.png"
    keymap_path = assets / "G915X.keymap.json"
    if not photo_path.is_file() or not keymap_path.is_file():
        raise SystemExit(
            f"g915heatmap: expected G915X.png and G915X.keymap.json in {assets}\n"
            "point --assets at the KeyboardHeatmap/Assets folder"
        )
    return photo_path, keymap_path


def default_stats_path() -> Path:
    system = Path("/run/g915fix/stats.json")
    if system.is_file():
        return system
    runtime = os.environ.get("XDG_RUNTIME_DIR")
    if runtime:
        candidate = Path(runtime) / "g915fix" / "stats.json"
        if candidate.is_file():
            return candidate
    return system


def load_live_stats(path: Path) -> Tuple[Optional[dict], Optional[str]]:
    try:
        with path.open("r", encoding="utf-8") as handle:
            data = json.load(handle)
    except FileNotFoundError:
        return None, "missing"
    except (OSError, json.JSONDecodeError) as exc:
        return None, str(exc)

    if not isinstance(data, dict) or not isinstance(data.get("keys", {}), dict):
        return None, "not a g915fix stats file"
    return data, None


def stats_to_photo(stats: dict, index: Dict[str, dict]):
    linux: CounterType[str] = Counter()
    for name, value in (stats.get("keys") or {}).items():
        try:
            count = int(value)
        except (TypeError, ValueError):
            continue
        if count > 0:
            linux[str(name)] += count

    mapped: CounterType[str] = Counter()
    unmapped: CounterType[str] = Counter()
    per_key_photo: Dict[str, str] = {}
    for name, count in linux.items():
        entry = map_key_name(name, index)
        if entry is None:
            unmapped[name] += count
        else:
            mapped[entry["name"]] += count
            per_key_photo[name] = str(entry["name"])
    return linux, mapped, unmapped, per_key_photo


def stats_payload(path: Path, index: Dict[str, dict]) -> dict:
    stats, error = load_live_stats(path)
    if stats is None:
        missing = error == "missing"
        hint = (
            f"Waiting for live stats at {path}. Enable them with "
            "stats_file = auto in /etc/g915fix.conf and restart g915fix "
            "(sudo systemctl restart g915fix), or pass --stats-file PATH."
            if missing
            else f"Cannot read {path}: {error}"
        )
        return {
            "ok": False,
            "missing": missing,
            "path": str(path),
            "hint": hint,
        }

    linux, mapped, unmapped, per_key_photo = stats_to_photo(stats, index)

    def number(value) -> float:
        try:
            return float(value)
        except (TypeError, ValueError):
            return 0.0

    now = time.time()
    updated = number(stats.get("updated"))
    started = number(stats.get("started"))
    age = max(0.0, now - updated) if updated else -1.0
    uptime = max(0.0, now - started) if started else -1.0

    last = stats.get("last")
    if isinstance(last, dict):
        key = str(last.get("key", ""))
        entry = map_key_name(key, index)
        last_time = number(last.get("time"))
        last = {
            "key": key,
            "photo": entry["name"] if entry is not None else None,
            "action": last.get("action"),
            "time": last_time,
            "age_s": max(0.0, now - last_time) if last_time else None,
        }
    else:
        last = None

    return {
        "ok": True,
        "path": str(path),
        "version": stats.get("version"),
        "mode": stats.get("mode"),
        "threshold_ms": stats.get("threshold_ms"),
        "started": started,
        "updated": updated,
        "age_s": age,
        "uptime_s": uptime,
        "stale": age < 0 or age > 8,
        "total": sum(linux.values()),
        "keys": dict(mapped),
        "linux": dict(linux),
        "unmapped": dict(unmapped),
        "photo": per_key_photo,
        "last": last,
    }


def render_live_html(keymap: dict) -> str:
    width = int(keymap["imageWidth"])
    height = int(keymap["imageHeight"])

    live_keys = []
    for key in keymap["keys"]:
        x = int(key["x"])
        y = int(key["y"])
        box_width = int(key["width"])
        box_height = int(key["height"])
        live_keys.append({
            "name": str(key["name"]),
            "x": x,
            "y": y,
            "width": box_width,
            "height": box_height,
            "labelX": int(key.get("labelX") or x + box_width / 2),
            "labelY": int(key.get("labelY") or y + box_height / 2),
        })

    keymap_json = json.dumps(
        {"imageWidth": width, "imageHeight": height, "keys": live_keys},
        separators=(",", ":"),
    ).replace("</", "<\\/")
    ramp_json = json.dumps([list(stop) for stop in RAMP], separators=(",", ":"))

    parts: List[str] = []
    add = parts.append
    add("<!doctype html>")
    add('<html lang="en"><head><meta charset="utf-8">')
    add("<title>G915X live stutter heatmap</title>")
    add('<meta name="viewport" content="width=device-width, initial-scale=1">')
    add(STYLE)
    add("""<style>
#live-status.live-warn { color: #ffb15c; }
#live-note { display: none; margin: 12px 0 0; }
#live-table { overflow-x: auto; }
</style></head><body><div class="wrap">""")
    add("<h1>G915X live stutter heatmap</h1>")
    add('<p class="sub" id="live-status">connecting…</p>')
    add("""<div class="stats">
<div class="stat"><div class="stat-val" id="s-total">—</div><div class="stat-lbl">filtered events</div></div>
<div class="stat"><div class="stat-val" id="s-keys">—</div><div class="stat-lbl">keys affected</div></div>
<div class="stat"><div class="stat-val" id="s-busiest">—</div><div class="stat-lbl">busiest key</div></div>
<div class="stat"><div class="stat-val" id="s-uptime">—</div><div class="stat-lbl">since service start</div></div>
<div class="stat"><div class="stat-val" id="s-last">—</div><div class="stat-lbl">last filtered</div></div>
</div>""")
    add('<p class="note" id="live-note"></p>')
    add("<h2>G915X photo</h2>")
    add('<p class="sub">Color intensity = filtered event count since the service started. '
        'Hover a key for its count.</p>')
    add('<div class="photo-controls">'
        '<button type="button" id="pz-out" title="Zoom out">&minus;</button>'
        '<span id="pz-label">100%</span>'
        '<button type="button" id="pz-in" title="Zoom in">+</button>'
        '<button type="button" id="pz-reset" title="Fit to page">Fit</button>'
        '</div>')
    add('<div class="photo-wrap">')
    add(f'<svg id="photo-svg" viewBox="0 0 {width} {height}" role="img" '
        'aria-label="G915X live stutter heatmap">')
    add(f'<image href="/photo.png" x="0" y="0" width="{width}" height="{height}"/>')
    add('<g id="overlays"></g>')
    add("</svg></div>")
    add("<h2>Per-key counts</h2>")
    add('<div id="live-table"><p class="sub">waiting for live stats…</p></div>')
    add('<footer>Live counts since the g915fix service started. '
        'The static report (<code>g915heatmap.py</code> without <code>--serve</code>) '
        'has the full journal history and the daily chart.</footer>')
    add("</div>")

    js = r"""<script>
(function() {
  const KEYMAP = __KEYMAP__;
  const RAMP = __RAMP__;
  const NS = "http://www.w3.org/2000/svg";
  const overlays = document.getElementById("overlays");
  const groups = new Map();

  for (const key of KEYMAP.keys) {
    const g = document.createElementNS(NS, "g");
    g.setAttribute("class", "pkey");
    g.dataset.key = key.name;
    const rect = document.createElementNS(NS, "rect");
    rect.setAttribute("x", key.x);
    rect.setAttribute("y", key.y);
    rect.setAttribute("width", key.width);
    rect.setAttribute("height", key.height);
    rect.setAttribute("rx", "8");
    rect.setAttribute("fill", "#000");
    rect.setAttribute("fill-opacity", "0");
    const text = document.createElementNS(NS, "text");
    text.setAttribute("x", key.labelX);
    text.setAttribute("y", key.labelY);
    text.setAttribute("text-anchor", "middle");
    text.setAttribute("dominant-baseline", "central");
    text.setAttribute("style", "font-size:42px");
    const title = document.createElementNS(NS, "title");
    title.textContent = key.name + ": 0 filtered events";
    g.append(rect, text, title);
    overlays.append(g);
    groups.set(key.name, {rect, text, title});
  }

  const fmt = (n) => Number(n || 0).toLocaleString();

  function ago(seconds) {
    if (seconds === null || seconds === undefined || seconds < 0) return "—";
    if (seconds < 1) return "now";
    if (seconds < 60) return Math.round(seconds) + "s ago";
    if (seconds < 3600) return Math.floor(seconds / 60) + "m ago";
    return Math.floor(seconds / 3600) + "h ago";
  }

  function uptime(seconds) {
    if (seconds === null || seconds === undefined || seconds < 0) return "—";
    const s = Math.floor(seconds % 60);
    const m = Math.floor((seconds / 60) % 60);
    const h = Math.floor(seconds / 3600);
    if (h > 0) return h + "h " + m + "m";
    if (m > 0) return m + "m " + s + "s";
    return s + "s";
  }

  function setStats(data) {
    const entries = Object.entries(data.linux || {}).sort((a, b) => b[1] - a[1]);
    document.getElementById("s-total").textContent = fmt(data.total);
    document.getElementById("s-keys").textContent = fmt(entries.length);
    document.getElementById("s-busiest").textContent =
      entries.length ? entries[0][0] + " (" + fmt(entries[0][1]) + ")" : "—";
    document.getElementById("s-uptime").textContent = uptime(data.uptime_s);
    document.getElementById("s-last").textContent = data.last
      ? (data.last.photo || data.last.key) + " · " + data.last.action + " · " + ago(data.last.age_s)
      : "—";

    const counts = data.keys || {};
    const max = Math.max(1, ...Object.values(counts));
    for (const [name, item] of groups) {
      const count = counts[name] || 0;
      item.title.textContent = name + ": " + fmt(count) +
        " filtered event" + (count === 1 ? "" : "s");
      if (count > 0) {
        const ratio = count / max;
        const index = Math.min(RAMP.length - 1,
                               Math.max(0, Math.floor(ratio * RAMP.length)));
        const colors = RAMP[index];
        item.rect.setAttribute("fill", colors[0]);
        item.rect.setAttribute("fill-opacity", "0.62");
        item.rect.setAttribute("stroke", colors[2]);
        item.rect.setAttribute("stroke-width", "3");
        item.text.textContent = fmt(count);
        item.text.setAttribute("style", "font-size:42px; fill:" + colors[1]);
      } else {
        item.rect.setAttribute("fill", "#000");
        item.rect.setAttribute("fill-opacity", "0");
        item.text.textContent = "";
      }
    }

    const table = document.getElementById("live-table");
    table.textContent = "";
    if (entries.length === 0) {
      const empty = document.createElement("p");
      empty.className = "sub";
      empty.textContent = "No filtered events yet since the service started.";
      table.append(empty);
      return;
    }

    const total = Math.max(1, data.total || 0);
    const tbl = document.createElement("table");
    const thead = document.createElement("thead");
    const headRow = document.createElement("tr");
    ["Linux key", "Photo key", "Count", "Share"].forEach((label, index) => {
      const th = document.createElement("th");
      th.textContent = label;
      if (index >= 2) th.className = "num";
      headRow.append(th);
    });
    thead.append(headRow);
    tbl.append(thead);

    const tbody = document.createElement("tbody");
    for (const [name, count] of entries.slice(0, 50)) {
      const row = document.createElement("tr");
      const nameCell = document.createElement("td");
      const code = document.createElement("code");
      code.textContent = name;
      nameCell.append(code);
      const photoCell = document.createElement("td");
      const photo = (data.photo || {})[name];
      const badge = document.createElement("span");
      badge.className = "badge" + (photo ? "" : " off");
      badge.textContent = photo || "not on photo";
      photoCell.append(badge);
      const countCell = document.createElement("td");
      countCell.className = "num";
      countCell.textContent = fmt(count);
      const shareCell = document.createElement("td");
      shareCell.className = "num";
      shareCell.textContent = ((count / total) * 100).toFixed(1) + "%";
      row.append(nameCell, photoCell, countCell, shareCell);
      tbody.append(row);
    }
    tbl.append(tbody);
    table.append(tbl);
  }

  async function refresh() {
    const status = document.getElementById("live-status");
    const note = document.getElementById("live-note");
    try {
      const response = await fetch("/api/stats", {cache: "no-store"});
      const data = await response.json();
      if (!data.ok) {
        status.textContent = "waiting for live stats";
        status.className = "sub live-warn";
        note.style.display = "block";
        note.textContent = data.hint || "No live stats yet.";
        return;
      }

      status.className = "sub";
      const mode = data.mode ? " · " + data.mode : "";
      const threshold = data.threshold_ms ? " " + data.threshold_ms + " ms" : "";
      status.textContent = "live" + mode + threshold + " · updated " + ago(data.age_s);
      status.title = data.path || "";
      if (data.stale) {
        note.style.display = "block";
        note.textContent = "The stats file has not changed for more than 8 seconds. " +
          "Is g915fix running?";
      } else {
        note.style.display = "none";
      }
      setStats(data);
    } catch (error) {
      status.textContent = "connection lost";
      status.className = "sub live-warn";
      note.style.display = "block";
      note.textContent = String(error);
    }
  }

  const svg = document.getElementById("photo-svg");
  const label = document.getElementById("pz-label");
  let pct = 100;
  function applyZoom() {
    svg.style.width = pct + "%";
    label.textContent = Math.round(pct) + "%";
  }
  document.getElementById("pz-in").addEventListener("click", () => {
    pct = Math.min(400, pct * 1.25); applyZoom();
  });
  document.getElementById("pz-out").addEventListener("click", () => {
    pct = Math.max(50, pct / 1.25); applyZoom();
  });
  document.getElementById("pz-reset").addEventListener("click", () => {
    pct = 100; applyZoom();
  });
  applyZoom();
  refresh();
  setInterval(refresh, 500);
})();
</script></body></html>"""
    add(js.replace("__KEYMAP__", keymap_json).replace("__RAMP__", ramp_json))
    return "".join(parts)


def create_server(host: str, port: int, keymap: dict, photo: bytes,
                  stats_path: Path):
    index = keymap_index(keymap)
    live_html = render_live_html(keymap).encode("utf-8")

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def do_GET(self):
            path = self.path.split("?", 1)[0]
            if path == "/":
                self.send_body(live_html, "text/html; charset=utf-8")
            elif path == "/api/stats":
                payload = json.dumps(stats_payload(stats_path, index),
                                     separators=(",", ":"))
                self.send_body(payload.encode("utf-8"),
                               "application/json; charset=utf-8")
            elif path == "/photo.png":
                self.send_body(photo, "image/png", "max-age=3600")
            elif path == "/favicon.ico":
                self.send_response(204)
                self.end_headers()
            else:
                self.send_error(404)

        def send_body(self, body: bytes, content_type: str,
                      cache: str = "no-store"):
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", cache)
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, fmt, *args):
            pass

    server = ThreadingHTTPServer((host, port), Handler)
    server.daemon_threads = True
    return server


def serve(args: argparse.Namespace) -> int:
    photo_path, keymap_path = load_assets(args.assets)
    keymap = load_keymap(keymap_path)
    try:
        photo = photo_path.read_bytes()
    except OSError as exc:
        raise SystemExit(f"g915heatmap: cannot read {photo_path}: {exc}") from exc

    stats_path = (Path(args.stats_file).expanduser()
                  if args.stats_file else default_stats_path())

    try:
        server = create_server(args.host, args.port, keymap, photo, stats_path)
    except OSError as exc:
        print(f"g915heatmap: cannot listen on {args.host}:{args.port}: {exc}",
              file=sys.stderr)
        print("Try --port 8788.", file=sys.stderr)
        return 1

    display_host = "127.0.0.1" if args.host in ("0.0.0.0", "::", "") else args.host
    if ":" in display_host and not display_host.startswith("["):
        display_host = f"[{display_host}]"
    url = f"http://{display_host}:{server.server_port}/"

    print(f"Live heatmap: {url}")
    print(f"Stats file:   {stats_path}")
    if not stats_path.is_file():
        print("Waiting for live stats. Enable stats_file = auto in "
              "/etc/g915fix.conf and restart g915fix, or pass --stats-file PATH.")
    print("Ctrl+C to stop.")

    if args.open:
        threading.Timer(0.3, webbrowser.open, [url]).start()

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print()
    finally:
        server.server_close()
    return 0


def build_report(args: argparse.Namespace) -> Report:
    photo_path, keymap_path = load_assets(args.assets)

    if args.log:
        lines, source = read_log(Path(args.log).expanduser())
    else:
        lines, source = read_journal(args.unit, args.user, args.since, args.until)

    counts, daily, dates, summary_lines = parse_lines(lines)
    keymap = load_keymap(keymap_path)
    index = keymap_index(keymap)

    mapped: CounterType[str] = Counter()
    unmapped: CounterType[str] = Counter()
    per_key_photo: Dict[str, str] = {}
    for name, count in counts.items():
        entry = map_key_name(name, index)
        if entry is None:
            unmapped[name] += count
        else:
            mapped[entry["name"]] += count
            per_key_photo[name] = str(entry["name"])

    try:
        photo = photo_path.read_bytes()
    except OSError as exc:
        raise SystemExit(f"g915heatmap: cannot read {photo_path}: {exc}") from exc

    return Report(
        title=args.title,
        counts=counts,
        daily=daily,
        dates=dates,
        keymap=keymap,
        photo=photo,
        source=source,
        summary_lines=summary_lines,
        mapped=mapped,
        unmapped=unmapped,
        per_key_photo=per_key_photo,
    )


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Render a G915X stutter heatmap from the g915fix journal summaries.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--log", metavar="FILE",
                        help="read a saved journal/log file instead of journalctl")
    parser.add_argument("--user", action="store_true",
                        help="read the per-user g915fix service journal")
    parser.add_argument("--unit", default="g915fix", help="systemd unit to read")
    parser.add_argument("--since", help="journalctl --since, e.g. '7 days ago'")
    parser.add_argument("--until", help="journalctl --until")
    parser.add_argument("--assets", help="directory containing G915X.png and G915X.keymap.json")
    parser.add_argument("-o", "--output", default="g915fix-heatmap.html",
                        help="output HTML path")
    parser.add_argument("--title", default="G915X keyboard stutter heatmap")
    parser.add_argument("--open", action="store_true",
                        help="open the report (or live page) with xdg-open")
    parser.add_argument("--serve", action="store_true",
                        help="run a live dashboard from the g915fix stats file")
    parser.add_argument("--stats-file", metavar="FILE",
                        help="live stats file for --serve (default: auto-detect)")
    parser.add_argument("--host", default="127.0.0.1",
                        help="live server bind address")
    parser.add_argument("--port", type=int, default=8787,
                        help="live server port")
    args = parser.parse_args(argv)

    if args.serve:
        if args.log:
            parser.error("--serve reads the live stats file; --log is for the static report")
        return serve(args)
    if args.stats_file:
        parser.error("--stats-file is only used with --serve")

    report = build_report(args)
    html_text = render_html(report)

    output = Path(args.output).expanduser()
    if output.parent and not output.parent.exists():
        output.parent.mkdir(parents=True, exist_ok=True)
    try:
        output.write_text(html_text, encoding="utf-8")
    except OSError as exc:
        raise SystemExit(f"g915heatmap: cannot write {output}: {exc}") from exc

    total = sum(report.counts.values())
    keys = len(report.counts)
    print(f"Parsed {report.summary_lines} summary line(s): {total:,} filtered event(s) across {keys} key(s).")
    if report.summary_lines == 0:
        print("No summary lines found. Is the service logging at info? "
              "Try: journalctl -u g915fix -n 20")
    print(f"Wrote {output.resolve()} ({output.stat().st_size / 1_000_000:.1f} MB)")

    if args.open:
        opener = shutil.which("xdg-open")
        if opener:
            subprocess.Popen([opener, str(output.resolve())],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        else:
            print("xdg-open not found; open the file in a browser.")

    return 0


if __name__ == "__main__":
    sys.exit(main())
