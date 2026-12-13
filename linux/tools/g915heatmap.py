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
import re
import shutil
import subprocess
import sys
from collections import Counter
from dataclasses import dataclass
from datetime import datetime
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
    add("""<style>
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
</style></head><body><div class="wrap">""")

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


def build_report(args: argparse.Namespace) -> Report:
    assets = Path(args.assets).expanduser() if args.assets else default_assets()
    photo_path = assets / "G915X.png"
    keymap_path = assets / "G915X.keymap.json"

    if not photo_path.is_file() or not keymap_path.is_file():
        raise SystemExit(
            f"g915heatmap: expected G915X.png and G915X.keymap.json in {assets}\n"
            "point --assets at the KeyboardHeatmap/Assets folder"
        )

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
    parser.add_argument("--open", action="store_true", help="open the report with xdg-open")
    args = parser.parse_args(argv)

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
