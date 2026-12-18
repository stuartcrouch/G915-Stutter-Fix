#!/usr/bin/env bash
# Remove g915fix. Configuration is kept unless --purge is given.
set -euo pipefail

MODE="system"
PURGE=0

usage() {
    cat <<'EOF'
Usage: uninstall.sh [--system | --user] [--purge]

  --system   remove the system service (needs sudo)
  --user     remove the per-user service
  --purge    also delete the configuration file
EOF
}

for arg in "$@"; do
    case "$arg" in
        --system) MODE="system" ;;
        --user)   MODE="user" ;;
        --purge)  PURGE=1 ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; echo "error: unknown option '$arg'" >&2; exit 2 ;;
    esac
done

if [ "$MODE" = "user" ]; then
    if [ "$(id -u)" -eq 0 ]; then
        echo "error: run --user as the desktop user, not with sudo" >&2
        exit 1
    fi
    if command -v systemctl >/dev/null 2>&1; then
        systemctl --user disable --now g915fix.service 2>/dev/null || true
    fi

    UNIT="$HOME/.config/systemd/user/g915fix.service"
    if [ -e "$UNIT" ]; then
        rm -f "$UNIT"
        echo "Removed $UNIT"
    fi
    if command -v systemctl >/dev/null 2>&1; then
        systemctl --user daemon-reload 2>/dev/null || true
    fi

    if [ -e "$HOME/.local/bin/g915fix" ]; then
        rm -f "$HOME/.local/bin/g915fix"
        echo "Removed $HOME/.local/bin/g915fix"
    fi

    if [ "$PURGE" -eq 1 ]; then
        rm -rf "${XDG_CONFIG_HOME:-$HOME/.config}/g915fix"
        echo "Removed the user configuration"
    else
        echo "Kept ${XDG_CONFIG_HOME:-$HOME/.config}/g915fix/config"
    fi

else
    [ "$(id -u)" -eq 0 ] || { echo "error: run with sudo" >&2; exit 1; }

    if command -v systemctl >/dev/null 2>&1; then
        systemctl disable --now g915fix.service 2>/dev/null || true
    fi

    for path in /etc/systemd/system/g915fix.service \
                /etc/udev/rules.d/70-g915fix.rules \
                /etc/udev/rules.d/99-g915fix.rules \
                /etc/modules-load.d/uinput.conf; do
        if [ -e "$path" ]; then
            rm -f "$path"
            echo "Removed $path"
        fi
    done

    if command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload 2>/dev/null || true
    fi
    if command -v udevadm >/dev/null 2>&1; then
        udevadm control --reload-rules 2>/dev/null || true
    fi

    rm -f /usr/local/bin/g915fix
    rm -rf /usr/local/share/doc/g915fix
    echo "Removed /usr/local/bin/g915fix"

    if [ "$PURGE" -eq 1 ]; then
        rm -f /etc/g915fix.conf
        echo "Removed /etc/g915fix.conf"
    else
        echo "Kept /etc/g915fix.conf"
    fi
fi

echo "Done. The physical keyboard is released as soon as the daemon stops."
