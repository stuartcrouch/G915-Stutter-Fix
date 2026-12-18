# G915 Stutter Fix — Linux

A Linux fork of **[G915-Stutter-Fix](https://github.com/lucduguaysita/G915-Stutter-Fix)**.
The upstream app fixes G915/G915X keyboard chatter on Windows (and has a macOS
port); this fork brings the same debounce behaviour to Linux. It grabs the
physical keyboard with `EVIOCGRAB`, applies the `BlockRepress` / `BlockRelease`
state machine, and forwards the surviving events through a `uinput` clone.

Because it works at the evdev layer, it filters **below X11, Wayland, Proton/Wine,
the console and raw-input games** — not just one session's user-mode input.

> **Linux 1.3.1** · C11 daemon, no runtime dependencies · optional Python 3
> heatmap · MIT licensed · fully offline
>
> Fork: `stuartcrouch/G915-Stutter-Fix`, branch **`linux`** (default) ·
> upstream: [`lucduguaysita/G915-Stutter-Fix`](https://github.com/lucduguaysita/G915-Stutter-Fix)
>
> [Full Linux documentation](linux/README.md) · [Upstream Windows/macOS README](README.upstream.md)

---

## Why this fork

The upstream application uses a Windows low-level keyboard hook and the macOS
port a `CGEventTap`. Linux has no equivalent user-mode hook. This fork therefore
works one layer lower, at the kernel's input interface:

```
physical keyboard ──EVIOCGRAB──► g915fix ── debounce ──► uinput clone ──► X11 / Wayland / Proton / console
```

The clone copies the keyboard's name, vendor/product id and capabilities, so
desktop settings and games treat it as the same keyboard. Stopping the daemon
releases the physical device; nothing is permanently changed.

The Windows and macOS sources are untouched. All new code lives in `linux/`, so
the fork can rebase on upstream and the port can be proposed upstream later.

## What it does

- Drops phantom double-presses and double-spaces (`BlockRepress`, the default).
- Keeps a held Ctrl/Shift or movement key held through a phantom release
  (`BlockRelease`, optional; adds up to the threshold to each release).
- Per-key thresholds, so a noisy space bar can be tightened without changing
  the letters.
- Excludes CapsLock (always) and Backspace/Enter (by default).
- Optional machine-speed burst bypass for hardware tokens (YubiKey and similar).
- Mirrors CapsLock/NumLock/ScrollLock LEDs back to the physical keyboard.
- Handles wireless sleep, KVM switches and reconnects.
- Filters only the keyboard interface of a G915/G915X by default — not its mouse,
  consumer-control or system-control siblings.
- Ships a systemd system service (covers the login screen), a per-user service,
  a CLI (`--list`, `--monitor`), an optional **live heatmap dashboard**, a
  static heatmap report with the full journal history, and optional
  **game detection** that switches mode while Fortnite (or another process) is
  running.

## Install

### Requirements

- Linux with `evdev` and `uinput` (`CONFIG_INPUT_UINPUT=m` or `=y`).
- `gcc` and `make` to build; no runtime dependencies.
- `systemd` for the service install (the daemon itself runs anywhere).
- Root for the system service. A per-user install needs read access to
  `/dev/input/event*` and write access to `/dev/uinput`.
- Python 3 only for the optional heatmap tool.

### System service (recommended)

```bash
git clone https://github.com/stuartcrouch/G915-Stutter-Fix
cd G915-Stutter-Fix/linux
sudo ./install.sh
```

The installer builds the daemon and installs:

| Path | Purpose |
| --- | --- |
| `/usr/local/bin/g915fix` | the daemon |
| `/etc/g915fix.conf` | configuration (kept on upgrade) |
| `/etc/systemd/system/g915fix.service` | starts at boot, before the display manager |
| `/etc/udev/rules.d/70-g915fix.rules` | lets the seat user use `uinput` and open the virtual keyboards |
| `/etc/modules-load.d/uinput.conf` | loads `uinput` at boot |
| `/usr/local/share/doc/g915fix/README.md` | the full Linux documentation |

It also restarts an already-running service, so a reinstall actually loads the
new binary. Check it:

```bash
systemctl status g915fix
journalctl -u g915fix -f
```

The system service starts before the display manager, so it also filters the
greeter/login screen.

### Per-user service (no root)

```bash
./install.sh --user
```

Installs `~/.local/bin/g915fix`, `~/.config/g915fix/config` and a systemd user
unit that starts when you log in. It does **not** cover the login screen. For LED
mirroring, install the udev rule once (the installer prints the command) or add
your user to the `input` group. Do not run the system and user services together.

### Manual run

```bash
make
sudo ./build/g915fix --config ./g915fix.conf
```

or point it at a device:

```bash
sudo ./build/g915fix --device /dev/input/event2 --threshold 28
```

`Ctrl+C` releases the keyboard and removes the virtual device.

### If `uinput` is missing

```bash
sudo modprobe uinput
```

If the module is not on disk for the running kernel (typical right after a kernel
package update), reboot into the installed kernel first. The daemon retries every
second and attaches as soon as `uinput` appears.

## Quick check

```bash
./build/g915fix --list
```

A G915/G915X exposes four interfaces; only the keyboard has a space bar and is
selected:

```text
* /dev/input/event2  Logitech G915 X LS                     keyboard  046d:c356 ...
  /dev/input/event3  Logitech G915 X LS Mouse               other     046d:c356 ...
  /dev/input/event4  Logitech G915 X LS Consumer Control    other     046d:c356 ...
  /dev/input/event5  Logitech G915 X LS System Control      other     046d:c356 ...
```

## Test it

### Unit and parser tests

```bash
cd linux
make test
```

This builds the daemon and runs:

- `filter_tests` — the exact Windows/macOS press sequences against the state machine.
- `keynames_tests` and `config_tests` — key aliases and every configuration setting.
- `heatmap_tests` — the journal parser, Linux→photo key mapping and HTML renderer.
- `proxy_test` — the end-to-end uinput test. It creates a synthetic keyboard,
  runs the real daemon against it, and checks chatter suppression, clean taps,
  CapsLock exclusion, LED mirroring, release timing, and that a second
  non-matching keyboard is left alone. It grabs its own virtual device first, so
  it cannot type into your desktop. It **skips** (exit 0) without input-device
  access.

For the full host integration test, run it as root:

```bash
sudo ./build/proxy_test ./build/g915fix
```

### VM test

If the host cannot load `uinput` (for example, right after a kernel update),
run the same integration test in a throwaway QEMU VM with no disk and no network:

```bash
make vm-test
```

Requires `qemu-system-x86_64`, `zstd`, `cpio` and a kernel tree containing
`vmlinuz` and `uinput.ko.zst`.

### Live stutter monitor

The service grabs the keyboard while running, so stop it first:

```bash
sudo systemctl stop g915fix
./build/g915fix --monitor
# focus any window and type, especially Space
# Ctrl+C when done
sudo systemctl start g915fix
```

The monitor is read-only: it does not grab or filter. While the service is
stopped, typing is unfiltered, so you see the raw chatter and whether the current
threshold would drop it:

```text
   1.234s  SPACE   press    DROP press   (4.1 ms after release)
```

If the gaps are larger than 28 ms, raise the threshold (see below).

### Heatmap

`tools/g915heatmap.py` is the Linux counterpart of `KeyboardHeatmap.exe`. It
reads the service's once-a-minute `filtered ...` summaries and renders a
self-contained HTML report with:

- the G915X photo with a heat overlay and count on each key,
- filtered events per day,
- a per-key table, including keys that are not on the photo.

```bash
python3 tools/g915heatmap.py --since "7 days ago" --open
```

From the repository root, use `python3 linux/tools/g915heatmap.py ...`. The report
is `g915fix-heatmap.html` in the current directory (override with `-o`).

- System service: the default. Per-user service: add `--user`.
- Saved journal: `journalctl -u g915fix -o short-iso > saved.log` then
  `--log saved.log`.
- Permission denied: run the tool with `sudo`, or save the journal as above.
- The service must log at `info` (the default) or `debug`; `log_level = warn`
  suppresses the static report's summaries.

The photo and key map come from `KeyboardHeatmap/Assets` in the repository; use
`--assets DIR` if they live elsewhere. Python 3 is the only requirement.

#### Live dashboard

The live dashboard is **opt-in**, because it is a diagnostic, not part of the
filter. Enable its stats file only while you want it:

```bash
sudo ./install.sh
sudoedit /etc/g915fix.conf       # add: stats_file = auto
sudo systemctl restart g915fix
python3 tools/g915heatmap.py --serve --open
# http://127.0.0.1:8787/
```

`stats_file = auto` uses the tmpfs runtime path (`/run/g915fix/stats.json` for
the system service, `$XDG_RUNTIME_DIR/g915fix/stats.json` for a per-user service),
so even enabled it does not write to the SSD. The default is `none`: no stats
file and no writes. A custom path writes there (and does reach the disk); the
static report needs no stats file at all.

- The live page counts events since the **service started**; restarting the
  service resets it. Use the static report for the full journal history and the
  daily chart.
- No debug logging is needed: the daemon writes the stats file regardless of
  `log_level`. It heartbeats every 5 seconds, so the page can show when the
  service has stopped.
- Options: `--port`, `--host`, `--stats-file`, `--open`, `--assets`.
- The upstream Windows/macOS apps do not have a live dashboard; their heatmap is
  the on-demand static report.

## Configuration

The service reads `/etc/g915fix.conf` (system) or
`~/.config/g915fix/config` (user). Edit it and restart:

```bash
sudo systemctl restart g915fix        # system
systemctl --user restart g915fix      # user
```

| Setting | Default | Meaning |
| --- | --- | --- |
| `mode` | `repress` | `repress` drops the phantom re-press; `release` withholds the phantom release; `off` passes everything. |
| `threshold_ms` | `28` | Debounce window in milliseconds. |
| `match` | `G915` | Case-insensitive device-name substring. |
| `device` | *(none)* | Exact device path; repeatable. When present, `match` is ignored. |
| `exclude` | `Back`, `Return` | Keys never filtered. `exclude = none` clears the defaults. CapsLock is always excluded. |
| `threshold.KEY` | | Per-key window, e.g. `threshold.SPACE = 60`. |
| `burst_bypass` | `false` | Pass machine-speed bursts (YubiKey OTP and similar). |
| `led_sync` | `true` | Mirror the lock-key LEDs to the physical keyboard. |
| `keyboard_only` | `true` | Name-matched devices need a space bar before they are attached. |
| `log_level` | `info` | `error`, `warn`, `info` or `debug`. |
| `stats_file` | `none` | Live stats for the dashboard: `none`, `auto` (tmpfs runtime path), or a path. |
| `game_processes` | *(empty)* | Optional process-name substrings (comma-separated) that trigger `game_mode` while running. |
| `game_mode` | `off` | Mode used while a game process is detected: `off`, `release` or `repress`. |

Key names are the Linux `input-event-codes` names, case-insensitive, with or
without the `KEY_` prefix (`SPACE`, `KEY_SPACE`, `LEFTCTRL`, `F1`, `BTN_LEFT`,
`57`, `0x39`). `Ctrl`, `Shift`, `Alt` and `Meta` expand to both sides; the
Windows spellings `Back` and `Return` are accepted.

### Tuning the space bar

The default 28 ms is below the biomechanical limit of a deliberate double-tap,
so it catches chatter without swallowing real typing. If double-spaces survive:

```ini
threshold.SPACE = 60
```

Then restart the service and check `journalctl -u g915fix` (or the heatmap).
If deliberate fast repeats are being swallowed, lower the value.

### Gaming

- The default `repress` mode adds no delay; it only drops duplicate presses that
  arrive faster than a human can tap. Mouse input is untouched.
- If a held movement key or Shift/Ctrl stutters, switch to `release` and use a
  tight window on those keys:

```ini
mode = release
threshold_ms = 28
threshold.W = 12
threshold.A = 12
threshold.S = 12
threshold.D = 12
threshold.LEFTSHIFT = 12
threshold.LEFTCTRL = 12
```

- The filter sits below Proton/Wine and X11/Wayland, so raw-input games get it
  too. It does not inject into a game, generate input or modify game files; it is
  not a macro or a cheat. Anti-cheat vendors make their own decisions.
- Fortnite's Linux beta (Proton + EAC Linux v2, as of December 2026) runs above
  this layer; if a game ever fails to see keys, stop the service once to isolate
  the cause.

### Detect Fortnite (or any game)

The daemon can watch for a process and switch mode while it is running, then
restore your normal mode on exit. For Fortnite under Proton:

```ini
game_processes = FortniteClient-Win64-Shipping
game_mode = release
```

- `game_mode = release` is the gaming-safe option: it stops swallowing normal
  presses, while still withholding phantom releases — so held movement keys and
  the space-bar debounce keep working. Releases are delayed by up to the
  threshold; set `threshold.W`/`A`/`S`/`D` to `12` if stops feel sticky.
- `game_mode = off` passes everything through while the game runs. That is raw
  input: no press swallowing, but the space-bar chatter returns in-game too.
- `game_processes` is a comma-separated, case-insensitive list matched against
  each process's `comm` and command line. The daemon checks `/proc` every 2
  seconds, so a switch can take up to ~2 s. If you enable `game_processes` and
  omit `game_mode`, it defaults to `off`.
- CLI overrides: `--game-process NAME` and `--game-mode MODE`.

While playing, confirm the process name:

```bash
ps -eo comm,args | grep -i fortnite
```

and watch the switch in the log:

```bash
journalctl -u g915fix -f
# g915fix: info: game detected (FortniteClient-Win64-Shipping): filter mode -> BlockRelease
# g915fix: info: game exited: filter mode -> BlockRepress
```

The upstream Windows app has profile-based game switching (profiles plus
Discord's game list); the Linux port uses this direct process-name switch
instead.

## How it works

- The daemon takes an exclusive grab on the physical keyboard, reads its evdev
  events, runs the same state machine as `src/KeyboardHookFilter.cs`, and writes
  the survivors to a `uinput` clone.
- The clone copies the name, id and capabilities, so libinput, desktop keyboard
  settings and games treat it as the same keyboard.
- `MSC_SCAN` travels with its key event; if the key is dropped or deferred, its
  scan code goes with it.
- LED state is read from the clone and written back to the physical keyboard every
  200 ms.
- A keyboard that sleeps, is unplugged or is switched through a KVM is released,
  rescanned and reattached. Keys already held during an attach are forwarded.
- The virtual device is created only after a successful grab and destroyed on
  exit, so a failed start never leaves a dead or duplicate keyboard.

## Differences from upstream

The filter **behaviour** is the same: `BlockRepress` / `BlockRelease`, the same
thresholds and per-key overrides, `BurstBypass`, `ExcludedKeys`, and CapsLock
always excluded. `filter_tests` replays the Windows/macOS sequences against the
Linux state machine.

| Area | Upstream (Windows app + macOS port) | This Linux fork |
| --- | --- | --- |
| Filter layer | Windows `WH_KEYBOARD_LL` hook; macOS `CGEventTap` | evdev `EVIOCGRAB` + `uinput` clone |
| Coverage | The signed-in user's session; Windows raw-input paths can bypass a user-mode hook | Whole input stack: X11, Wayland, the console, Proton/Wine and raw-input games |
| Language/runtime | C# .NET Framework 4.8; Swift | C11 daemon, no runtime dependencies |
| UI | Windows tray; macOS menu bar | systemd service + CLI (`--list`, `--monitor`, `--device`, `--threshold`) |
| Config | JSON | INI-style |
| Heatmap | `KeyboardHeatmap.exe` (static report) | `linux/tools/g915heatmap.py` (Python 3; static report + live dashboard) |
| Install | `.exe` / `.app` | systemd system or per-user service, udev rule, module-load file |
| Login screen | Starts at Windows sign-in / macOS login, not the logon UI | System service is ordered before the display manager and covers the greeter |
| LEDs | Left to the OS/driver | Mirrored between the clone and the physical keyboard |
| Mouse debounce | Windows only | Not ported |
| Profiles / game auto-switch | Windows only (profiles + Discord game list) | Optional process-name mode switch (`game_processes` / `game_mode`); profiles not ported |
| Update checker | Windows only | Not ported (fully offline) |

The port is additive: no Windows or macOS source was modified. The upstream
README is preserved as [`README.upstream.md`](README.upstream.md).

### Not ported

- Mouse-button debouncing.
- Named profiles and the Discord game list. The Linux port has a focused
  process-name switch instead (`game_processes` / `game_mode`).
- The startup update checker.
- The Windows tray / macOS menu-bar interface. Use `systemctl`, `journalctl`,
  `--list`, `--monitor` and the heatmap instead.

## Troubleshooting

**`--monitor` shows only my typing and no events.** The service is running and
holds the keyboard. Stop it first (`sudo systemctl stop g915fix`), monitor, then
start it again.

**`permission denied` on `/dev/input/eventX` or `/dev/uinput`.** Use the system
service (root), or give the user read access to the input devices and write
access to `uinput` (the udev rule / `input` group).

**`uinput` is missing.** `sudo modprobe uinput`; reboot if the running kernel's
modules were replaced by an update.

**The daemon grabbed an extra keyboard.** Before 1.0.1 the name match was not
enforced after opening a device, so every keyboard was attached. Reinstall 1.0.1
or later. By default only names containing `G915` and having a space bar are
attached; the ATEN/KVM keyboard is left alone. If you actually use the KVM
keyboard, add its `/dev/input/by-id/...` path as a second `device` line.

**Only one of the system and user services should run.** The second cannot grab
the keyboard and will only log retries.

**A lighting or key-ripple plugin stops reacting when g915fix runs.** Such a
tool is reading the physical keyboard's evdev node, which g915fix has grabbed.
The virtual keyboard has the same name and receives the keys; make sure the
udev rule is installed (`sudo ./install.sh`, which installs `70-g915fix.rules`
and removes the old `99-` copy) and restart the plugin so it rescans `/dev/input`
and opens the clone. The rule must run before `71-seat.rules` / `73-seat-late.rules`
or the clone gets no user ACL. OpenRGB's own lighting/effects are unaffected —
only tools that read key events from evdev are.

**The keyboard disappears for a moment.** A service restart or wireless reconnect
releases and recreates the clone; the daemon rescans every second.

**LUKS / initramfs passwords are not filtered.** The daemon starts after the
initramfs, so typing before the root filesystem is mounted is out of scope.

More detail: [`linux/README.md`](linux/README.md).

## Fork and upstream status

- Fork: <https://github.com/stuartcrouch/G915-Stutter-Fix>
- Default branch: `linux`
- Tags: `linux-v1.0.0`, `linux-v1.0.1`, `linux-v1.1.0`, `linux-v1.2.0`, `linux-v1.2.1`, `linux-v1.3.0`, `linux-v1.3.1`
- Upstream: <https://github.com/lucduguaysita/G915-Stutter-Fix> (`main` is the
  Windows/macOS project)
- No upstream PR has been opened yet. The Linux port is all new files under
  `linux/` plus this Linux README, `README.upstream.md` and the changelog entry;
  an upstream PR can carry the port with the original README plus a short Linux
  section.

## License

MIT, the same license as the upstream project. See [`LICENSE`](LICENSE).
The debounce state machine is a port of `src/KeyboardHookFilter.cs`; the Linux
daemon and heatmap are maintained in this fork.
