#!/usr/bin/env bash
# Build and install g915fix.
#
#   sudo ./install.sh            system service (starts at boot, covers the
#                                display-manager login screen)
#   ./install.sh --user          per-user service (starts at login, no root)
#
# Existing configuration files are never overwritten.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODE="system"

usage() {
    cat <<'EOF'
Usage: install.sh [--system | --user]

  --system   install /usr/local/bin/g915fix plus a systemd system service
             and udev rule (needs sudo; recommended)
  --user     install into ~/.local/bin plus a systemd user service
             (no root; starts when you log in)
EOF
}

warn() { echo "warning: $*" >&2; }
die()  { echo "error: $*" >&2; exit 1; }

for arg in "$@"; do
    case "$arg" in
        --system) MODE="system" ;;
        --user)   MODE="user" ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "unknown option '$arg'" ;;
    esac
done

cd "$HERE"

if [ "$MODE" = "user" ] && [ "$(id -u)" -eq 0 ]; then
    die "run --user as the desktop user, not with sudo"
fi

command -v make >/dev/null 2>&1 || die "make is required"
command -v cc >/dev/null 2>&1 || die "a C compiler is required"

echo "Building g915fix..."
make all

# When invoked through sudo, do not leave a root-owned build tree behind.
if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != "root" ]; then
    chown -R "$SUDO_USER": "$HERE/build" 2>/dev/null || true
fi

if [ "$MODE" = "user" ]; then
    BIN_DIR="$HOME/.local/bin"
    CONF_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/g915fix"
    CONF="$CONF_DIR/config"
    UNIT_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"

    mkdir -p "$BIN_DIR" "$CONF_DIR" "$UNIT_DIR"
    install -m 755 build/g915fix "$BIN_DIR/g915fix"

    if [ -e "$CONF" ]; then
        echo "Keeping existing configuration $CONF"
    else
        install -m 644 g915fix.conf "$CONF"
        echo "Installed configuration $CONF"
    fi

    install -m 644 g915fix-user.service "$UNIT_DIR/g915fix.service"

    if command -v systemctl >/dev/null 2>&1 &&
       systemctl --user show-environment >/dev/null 2>&1; then
        systemctl --user daemon-reload
        systemctl --user enable g915fix.service
        systemctl --user restart g915fix.service
        echo
        echo "g915fix user service installed and started."
        echo "  systemctl --user status g915fix"
        echo "  journalctl --user -u g915fix -f"
    else
        echo
        echo "systemd --user is not available here; start it manually with:"
        echo "  $BIN_DIR/g915fix --config $CONF"
    fi

    if [ -e /etc/systemd/system/g915fix.service ]; then
        warn "a system-wide g915fix service is also installed. Do not run both;"
        warn "stop one (sudo systemctl disable --now g915fix, or systemctl --user disable --now g915fix)."
    fi
    if [ ! -w /dev/uinput ]; then
        warn "/dev/uinput is not writable by this user."
        warn "Install the udev rule (sudo install -m 644 70-g915fix.rules /etc/udev/rules.d/)"
        warn "and/or make sure the uinput module is loaded (sudo modprobe uinput)."
    fi
    warn "for LED mirroring, install the udev rule once (it also grants access to"
    warn "the virtual keyboard):"
    warn "  sudo install -m 644 $HERE/70-g915fix.rules /etc/udev/rules.d/70-g915fix.rules"
    warn "  sudo rm -f /etc/udev/rules.d/99-g915fix.rules"
    warn "  sudo udevadm control --reload-rules"
    echo
    echo "Note: a user service starts after you log in, so the display-manager"
    echo "login screen is not filtered. Use the system install for that."

else
    [ "$(id -u)" -eq 0 ] || die "run with sudo: sudo ./install.sh (or ./install.sh --user)"

    install -m 755 build/g915fix /usr/local/bin/g915fix
    install -d /etc/systemd/system /etc/udev/rules.d /etc/modules-load.d
    install -d /usr/local/share/doc/g915fix

    if [ -e /etc/g915fix.conf ]; then
        echo "Keeping existing configuration /etc/g915fix.conf"
    else
        install -m 644 g915fix.conf /etc/g915fix.conf
        echo "Installed configuration /etc/g915fix.conf"
    fi

    install -m 644 g915fix.service /etc/systemd/system/g915fix.service
    install -m 644 70-g915fix.rules /etc/udev/rules.d/70-g915fix.rules
    rm -f /etc/udev/rules.d/99-g915fix.rules
    install -m 644 README.md /usr/local/share/doc/g915fix/README.md
    echo "uinput" > /etc/modules-load.d/uinput.conf

    if command -v modprobe >/dev/null 2>&1; then
        if ! modprobe uinput 2>/dev/null; then
            warn "could not load the uinput module now; the service will retry."
            warn "If the kernel was just updated, reboot into the new kernel first."
        fi
    fi
    if command -v udevadm >/dev/null 2>&1; then
        udevadm control --reload-rules 2>/dev/null || true
        udevadm trigger --name-match=uinput 2>/dev/null || true
        udevadm trigger --subsystem-match=input --action=change 2>/dev/null || true
    fi

    if command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload
        systemctl enable g915fix.service
        systemctl restart g915fix.service
        sleep 1
        systemctl --no-pager --lines=8 status g915fix.service || true
        echo
        echo "g915fix system service installed."
        echo "  systemctl status g915fix"
        echo "  journalctl -u g915fix -f"
        echo "  sudo systemctl restart g915fix   # after editing /etc/g915fix.conf"
    else
        echo
        echo "systemd is not available here; run it manually with:"
        echo "  /usr/local/bin/g915fix --config /etc/g915fix.conf"
    fi

fi
