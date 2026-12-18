# G915 Stutter Fix — Linux

A dependency-free Linux port of the same debounce algorithm as the Windows and
macOS versions. It makes a chattering G915/G915X (or any keyboard with the same
defect) stop producing phantom double-presses, double spaces and broken held
keys.

The Windows app uses a `WH_KEYBOARD_LL` hook and the macOS app a `CGEventTap`.
Linux has no equivalent user-mode hook, so this version sits one layer lower:
it takes an exclusive grab on the physical keyboard with `EVIOCGRAB`, reads its
evdev events, runs the identical `BlockRepress` / `BlockRelease` state machine,
and forwards what survives through a `uinput` clone of the device. Because the
filter is below X11 and Wayland, **every** consumer gets the cleaned-up stream:
native Wayland apps, XWayland apps, the console, SDL/Proton games reading evdev
directly, and raw-input games.

No drivers, no firmware flashing, no kernel patch. Stopping the daemon releases
the physical keyboard immediately and leaves the system exactly as it was.

> **Version 1.3.1**, Linux (evdev + uinput) · C11 daemon, no runtime
> dependencies · optional Python 3 heatmap · MIT licensed · fully offline.
>
> Linux fork landing page: [`../README.md`](../README.md). Upstream Windows/macOS
> README: [`../README.upstream.md`](../README.upstream.md).
> This file is the full Linux documentation.

---

## Requirements

- Linux with `evdev` and `uinput` (`CONFIG_INPUT_UINPUT=m` or `=y`).
  Most desktop distributions ship `uinput` as a module and load it on demand.
- `systemd` only for the installer's service; the daemon runs anywhere.
- To build: a C compiler and `make`. Nothing else at runtime.
- To attach a keyboard: read/write access to `/dev/input/event*` and
  `/dev/uinput`. The system service runs as root, so it just works. A manual
  or per-user run needs the `input` group and write access to `/dev/uinput`
  (the shipped udev rule grants the active seat user access to `uinput`).

## Install

### System service (recommended)

```bash
git clone https://github.com/stuartcrouch/G915-Stutter-Fix
cd G915-Stutter-Fix/linux
sudo ./install.sh
```

This builds the daemon and installs:

| Path | Purpose |
| --- | --- |
| `/usr/local/bin/g915fix` | the daemon |
| `/etc/g915fix.conf` | configuration (never overwritten on upgrade) |
| `/etc/systemd/system/g915fix.service` | starts at boot, before the display manager |
| `/etc/udev/rules.d/70-g915fix.rules` | lets the seat user use `uinput` and open the virtual keyboards |
| `/etc/modules-load.d/uinput.conf` | loads `uinput` at boot |

The service starts immediately. It covers the display-manager login screen as
well as the desktop because it is ordered `Before=display-manager.service`.

```bash
systemctl status g915fix
journalctl -u g915fix -f
```

### Per-user service (no root)

```bash
./install.sh --user
```

Installs `~/.local/bin/g915fix`, `~/.config/g915fix/config` and a systemd user
unit that starts when you log in. It does **not** cover the greeter/login
screen, and it needs read access to the keyboard (typically the `input` group).
Use this to try the filter without touching system files.

```bash
systemctl --user status g915fix
journalctl --user -u g915fix -f
```

Do not run the system and user services at the same time: the second cannot
grab the keyboard and will only log a retry.

### Manual run

```bash
make
sudo ./build/g915fix --config ./g915fix.conf
```

or without a config file:

```bash
sudo ./build/g915fix --device /dev/input/event2 --threshold 28
```

`Ctrl+C` releases the keyboard and removes the virtual device.

### If `uinput` is not available

The daemon needs `/dev/uinput` to create the replacement keyboard:

```bash
sudo modprobe uinput
```

If that says the module cannot be found, the running kernel's module tree may
be gone after a package upgrade. Reboot into the installed kernel (on Arch and
CachyOS, check `uname -r` against `ls /usr/lib/modules`) and then reinstall or
`sudo modprobe uinput`. Until then the daemon keeps retrying every second and
starts filtering as soon as the module appears.

## Quick check

List the input devices, which ones match, and which are keyboards:

```bash
./build/g915fix --list
```

A G915/G915X exposes four interfaces; only the first has a space bar and is
attached:

```text
* /dev/input/event2  Logitech G915 X LS                     keyboard  046d:c356 ...
  /dev/input/event3  Logitech G915 X LS Mouse               other     046d:c356 ...
  /dev/input/event4  Logitech G915 X LS Consumer Control    other     046d:c356 ...
  /dev/input/event5  Logitech G915 X LS System Control      other     046d:c356 ...
```

The `*` line is the one the default `match = G915` and `keyboard_only = true`
select.

## How it works

```
physical keyboard ──EVIOCGRAB──► g915fix ──uinput──► virtual keyboard ──► apps
                                  │
                                  └─ debounce state machine
```

- The clone copies the physical device's name, vendor/product id, key bitmap,
  scan-code and LED capabilities, so udev, libinput and desktop keyboard
  settings treat it as the same device.
- `MSC_SCAN` events travel with their `EV_KEY`; if a key event is dropped or
  deferred, its scan code goes with it.
- CapsLock, NumLock and ScrollLock LEDs are read from the clone and written
  back to the physical keyboard every 200 ms, so the indicator lights keep
  working.
- If the keyboard goes to sleep, is unplugged, or is switched through a KVM,
  the daemon releases it, rescans, and attaches the clone again when the device
  returns.
- Keys already held while the daemon attaches are forwarded as presses so
  nothing is left logically stuck up.
- The virtual device is created only after a successful grab, and destroyed on
  exit, so a failed start never leaves a dead keyboard or a duplicate one.

## Configuration

The service reads `/etc/g915fix.conf` (system) or
`~/.config/g915fix/config` (user). Edit it and restart:

```bash
sudo systemctl restart g915fix        # system
systemctl --user restart g915fix      # user
```

Every setting has a command-line override; `./build/g915fix --help` lists them.

| Setting | Default | Meaning |
| --- | --- | --- |
| `mode` | `repress` | `repress` drops the phantom second press; `release` withholds the phantom release. |
| `threshold_ms` | `28` | Debounce window in milliseconds. |
| `match` | `G915` | Case-insensitive device-name substring. |
| `device` | *(none)* | Exact device path; repeatable. When present, `match` is ignored. |
| `exclude` | `Back`, `Return` | Keys never filtered. `exclude = none` clears the defaults. CapsLock is always excluded. |
| `threshold.KEY` | | Per-key window, e.g. `threshold.SPACE = 60`. |
| `burst_bypass` | `false` | Pass machine-speed bursts (YubiKey OTP and similar). |
| `led_sync` | `true` | Mirror the lock-key LEDs to the physical keyboard. |
| `keyboard_only` | `true` | Name-matched devices need a space bar before they are attached. |
| `log_level` | `info` | `error`, `warn`, `info` or `debug`. |
| `stats_file` | `none` | Live dashboard stats: `none` (off), `auto` (tmpfs runtime path), or a path. |
| `game_processes` | *(empty)* | Process-name substrings (comma-separated) that trigger `game_mode` while running. |
| `game_mode` | `off` | Mode while a game process is detected: `off`, `release` or `repress`. |

Key names are the Linux `input-event-codes` names, case-insensitive, with or
without the `KEY_` prefix: `SPACE`, `KEY_SPACE`, `LEFTCTRL`, `F1`, `BTN_LEFT`,
`57`, `0x39`. Generic `Ctrl`, `Shift`, `Alt` and `Meta` expand to both sides,
and the Windows spellings `Back` and `Return` are accepted.

### Choosing the mode

- **Typing: one tap gives one character** (double letters, double spaces) →
  `repress` (default).
- **Held keys break** (`Ctrl` lets go mid-shortcut, a game character stops
  moving, held Space stutters) → `release`. Every release is then delayed by up
  to `threshold_ms`, which is the cost of keeping it held through a bounce.
- **No filtering** → `off` passes every event through.

The default is `repress` because that is the everyday typing symptom.

### Game detection

Optional: switch mode while a game is running and restore it on exit.

```ini
game_processes = FortniteClient-Win64-Shipping
game_mode = release
```

- `game_processes` is a comma-separated, case-insensitive list matched against
  each process's `comm` and command line. The daemon scans `/proc` every 2
  seconds (up to ~2 s delay on start/exit), skipping itself and its ancestors.
- `game_mode` is `off` (pass-through, the default when a process matches),
  `release` (no normal press swallowing, held/space protection kept) or
  `repress` (same as `mode`).
- Fortnite under Proton exposes the game binary as
  `FortniteClient-Win64-Shipping.exe`; the substring above matches it. Confirm
  with `ps -eo comm,args | grep -i fortnite`.
- The log names the switch:
  `game detected (...): filter mode -> BlockRelease` and
  `game exited: filter mode -> BlockRepress`.
- CLI: `--game-process NAME` and `--game-mode MODE`.

### Tuning the window

28 ms matches the Windows default. The hardware bounce varies by unit and can
be 40-70 ms, especially on the space bar. If chatter survives:

```ini
threshold_ms = 50
# or just the noisy key:
threshold.SPACE = 60
```

If deliberate fast double-taps of one key are being swallowed, lower the
window (or set a per-key override). In `release` mode, a tight per-key window
on movement keys is a good compromise:

```ini
mode = release
threshold.W = 12
threshold.A = 12
threshold.S = 12
threshold.D = 12
```

## Verifying it is working

With the service running, check the journal:

```bash
journalctl -u g915fix -f
```

Set `log_level = debug` to see every filtered event and its timing:

```text
g915fix: debug: filtered SPACE press (4.1 ms after release)
g915fix: debug: held A through a bounce (5.8 ms after release)
g915fix: debug: deferred SPACE release for 28.0 ms
```

At the default `info` level it prints one line a minute only when something was
filtered:

```text
g915fix: info: filtered 12 event(s) in the last minute: SPACE 11, A 1
```

To see what the hardware is actually doing, stop the service (a grabbed device
produces no events for other readers) and run the read-only monitor:

```bash
sudo systemctl stop g915fix
sudo ./build/g915fix --monitor
# type on the keyboard; Ctrl+C to stop
sudo systemctl start g915fix
```

It prints each key edge and whether the current threshold would filter it:

```text
   1.234s  SPACE          press    DROP press        (4.1 ms after release)
   1.238s  SPACE          release  pass
```

The monitor never grabs anything, so the desktop keeps working normally.

## Heatmap

`tools/g915heatmap.py` is the Linux counterpart of the Windows
`KeyboardHeatmap.exe`. It reads the service's once-a-minute `filtered ...`
summaries and renders a self-contained HTML report with:

- the G915X photo with a heat overlay and count on every key,
- filtered events per day,
- a per-key table, including keys that are not on the photo.

```bash
cd ~/src/G915-Stutter-Fix/linux
python3 tools/g915heatmap.py --since "7 days ago" --open
```

The report is `g915fix-heatmap.html` in the current directory; use `-o` to put it
elsewhere. The photo is embedded, so the file is about 7 MB but opens on its own.

| Option | Purpose |
| --- | --- |
| `--since`, `--until` | Passed to `journalctl` (`"7 days ago"`, an ISO date, ...). |
| `--user` | Read the per-user service journal instead of the system one. |
| `--log FILE` | Read a saved journal/log instead of running `journalctl`. |
| `-o FILE` | Output path. |
| `--assets DIR` | Directory holding `G915X.png` and `G915X.keymap.json`. |
| `--open` | Open the report with `xdg-open`. |

The heatmap uses the summary lines the daemon writes at `log_level = info` (the
default) or `debug`; no per-event logging is needed. If `journalctl` reports a
permission error, run the tool with `sudo`, or save the journal first:

```bash
journalctl -u g915fix -o short-iso > /tmp/g915fix.log
python3 tools/g915heatmap.py --log /tmp/g915fix.log
```

The photo and key boxes come from `KeyboardHeatmap/Assets` in the repository, so
the tool is run from the checkout (a symlink in `~/.local/bin` also works because
the script resolves its real path). Python 3 is the only requirement; the daemon
itself stays dependency-free.

### Live dashboard

The live dashboard is opt-in. Enable the daemon's stats file only while you want
it; the default is off and the filter/static report do not need it:

```bash
sudo ./install.sh
sudoedit /etc/g915fix.conf       # add: stats_file = auto
sudo systemctl restart g915fix
python3 tools/g915heatmap.py --serve --open
# http://127.0.0.1:8787/
```

`stats_file = auto` uses the tmpfs runtime path (`/run/g915fix/stats.json` as
root, `$XDG_RUNTIME_DIR/g915fix/stats.json` as a user), so it does not write to
the SSD. `none` (the default) disables it; a custom path writes there. The
daemon heartbeats every five seconds while enabled, so the page can distinguish
"running but quiet" from "stopped".

| Option | Purpose |
| --- | --- |
| `--serve` | Run the live dashboard instead of writing a static report. |
| `--stats-file FILE` | Read a specific stats file (default: auto-detect). |
| `--host`, `--port` | Bind address and port for the local dashboard. |
| `--open` | Open the dashboard with `xdg-open`. |

The stats file lives at `/run/g915fix/stats.json` for the system service and
`$XDG_RUNTIME_DIR/g915fix/stats.json` for a per-user service; the systemd units
create the runtime directory. The daemon writes it atomically, heartbeats every
5 seconds, and resets the counts when it restarts. The static report remains the
way to see the full journal history and the daily chart. The live dashboard is a
Linux addition; the upstream heatmap is static.

If the page says it is waiting for stats, the installed daemon predates 1.2.0:
`sudo ./install.sh` and reload. If the page says the stats are stale, the service
is not running.

## Troubleshooting

**`permission denied` on `/dev/input/eventX` or `/dev/uinput`.** Use the system
service (root), or add your user to the `input` group and install the udev
rule, then log out and back in.

**`uinput` is missing.** `sudo modprobe uinput`. If the module is not on disk
for the running kernel, reboot after the kernel update.

**`grabbed by another program`.** Another evdev grabber is running
(`keyd`, `interception-tools`, `kmonad`, another copy of `g915fix`). Stop one of
them; two programs cannot own the same keyboard.

**Keyboard not found.** Run `--list`, then either widen `match` (e.g. `G915
X`) or use an explicit `device = /dev/input/by-id/...`. A KVM can change the
name the machine sees; match the name that `--list` reports.

**Still double-spacing.** Raise `threshold_ms` (try 40, 60, 80) or set
`threshold.SPACE`. Use `--monitor` to see the actual gap.

**Held keys still break.** Switch to `mode = release`.

**Game detection does not trigger.** Check the process name/command line while
playing (`ps -eo comm,args | grep -i fortnite`) and add a matching substring to
`game_processes`; watch `journalctl -u g915fix -f` for the `game detected` line.
The scan runs every 2 seconds.

**Lights don't change.** Make sure `led_sync = true`; the first pass mirrors
the clone's state (usually all off) to the physical keyboard, and the desktop
sets CapsLock/NumLock on the clone afterwards.

**The keyboard disappears for a moment.** That is a daemon restart
(`systemctl restart g915fix`) or a wireless reconnect; the service rescans every
second and reattaches.

**LUKS / initramfs passwords are not filtered.** The daemon runs after the
initramfs, so typing before the root filesystem is mounted is out of scope.

**The heatmap is empty.** The static report reads the once-a-minute summaries, so
the service must be at `log_level = info` or `debug` and must have filtered
something. Check `journalctl -u g915fix -n 20`; after changing the config, restart
the service.

**A lighting or key-ripple plugin stops reacting when g915fix runs.** It is
reading the physical keyboard's event node, which g915fix has grabbed. The
clone has the same name and receives the forwarded keys; with the udev rule
installed, the plugin's scan opens it too. Make sure the rule is at
`70-g915fix.rules` (reinstall `sudo ./install.sh`; it removes the old `99-`
copy, which ran after the seat/uaccess passes and left the clone without an
ACL) and restart the plugin so it rescans. If OpenRGB's SDK lighting still
works, the OpenRGB config is fine — only evdev key readers are affected.

**The live dashboard says it is waiting for stats.** Enable it with
`stats_file = auto` in `/etc/g915fix.conf`, restart g915fix, and rerun
`--serve`. The default is off; the live stats file is independent of
`log_level`.

**The live dashboard says its stats are stale.** The daemon is not running (its
5-second heartbeat stopped). Check `systemctl status g915fix`.

**Mouse debouncing, named profiles, the Discord game list, the update checker and
the tray app are not ported.** The heatmap is ported as `tools/g915heatmap.py`
and game detection is available through `game_processes` / `game_mode`. With the
default settings the G915's mouse, consumer-control and system-control
interfaces are never grabbed.

## Tests

```bash
make test
```

- `filter_tests` replays the exact Windows/macOS press sequences against the
  state machine.
- `keynames_tests` and `config_tests` pin the key-name aliases (`Ctrl`, `Back`,
  `SPACE`/`KEY_SPACE`/`57`) and every configuration setting.
- `heatmap_tests` pin the journal parser, the Linux-to-photo key mapping, the
  HTML renderer, the live stats mapping and the live HTTP server.
- `proxy_test` creates a synthetic G915 keyboard with `uinput`, runs the real
  daemon against it, and checks the forwarded stream for chatter suppression,
  clean taps, CapsLock exclusion, LED mirroring, `BlockRelease` timing, the
  stats file and game detection (a fake process switches the filter to `off`
  and the base mode returns when it exits). It also creates a second,
  non-matching keyboard and asserts the daemon leaves it alone, which pins the
  name-selection rule. It grabs its own virtual device
  first, so a test can never type into the desktop. It skips (exit 0) if
  `/dev/uinput` is unavailable, or if the user cannot open the event nodes it
  creates; run it as root or from a user in the `input` group for the full
  check:

  ```bash
  sudo ./build/proxy_test ./build/g915fix
  ```

On a machine whose running kernel cannot load `uinput` (typically right after a
kernel update, before rebooting), run the same test in a throwaway VM:

```bash
make vm-test
```

`tests/run_vm_test.sh` boots the installed kernel and its matching `uinput`
module in QEMU with no disk and no network, runs the integration test, and
shuts the VM down. It needs `qemu-system-x86_64`, `zstd` and `cpio`.

## Design notes

- **Why not an X11 hook?** XRecord/XTEST only see X11, add latency, cannot
  suppress Wayland input, and games reading evdev directly bypass them
  entirely. `EVIOCGRAB` + `uinput` is the same layer `keyd`,
  `interception-tools` and `evsieve` use.
- **Why root?** Reading a keyboard and creating an input device are privileged
  operations. The daemon itself is small, makes no network access, and never
  writes key contents anywhere. At `debug` it logs the key name and timing of a
  filtered event; at the default `info` it logs only counts. Stop the service
  and the grab is gone.
- **No kernel module or driver.** It uses the kernel's standard evdev/uinput
  interfaces, so it survives kernel updates and works on every desktop.
- **The virtual device is indistinguishable from the keyboard** to libinput
  (same name, id and capabilities), which keeps keyboard layouts and per-device
  settings working.

## License

MIT, the same license as the rest of the repository. The debounce state
machine is a port of `src/KeyboardHookFilter.cs`.
