#!/usr/bin/env bash
# Boot a throwaway VM with the host's installed kernel and run the uinput
# end-to-end test inside it. This exists because a host that has just updated
# its kernel often cannot load uinput until it reboots: the running kernel's
# module tree is gone, while the newly installed tree (and its vmlinuz) is
# complete. The VM uses no disk and no network, so the only side effect is a
# few seconds of CPU.
#
# Requirements: qemu-system-x86_64, zstd, cpio, gzip, a static-capable cc, and a
# kernel tree containing both vmlinuz and uinput.ko.zst (Arch/CachyOS put them
# in /usr/lib/modules/<version>).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$HERE"

die() { echo "vm-test: $*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "$1 is required"; }

need cc
need cpio
need gzip
need qemu-system-x86_64
need zstd

find_kernel_tree() {
    local dir
    for dir in "/usr/lib/modules/$(uname -r)" \
               $(ls -1d /usr/lib/modules/* 2>/dev/null | sort -V -r); do
        if [ -f "$dir/vmlinuz" ] &&
           [ -f "$dir/kernel/drivers/input/misc/uinput.ko.zst" ]; then
            printf '%s\n' "$dir"
            return 0
        fi
    done
    return 1
}

MODULE_DIR="$(find_kernel_tree || true)"
if [ -z "$MODULE_DIR" ]; then
    echo "vm-test: SKIP (no kernel tree with vmlinuz and uinput.ko.zst found)"
    exit 0
fi

KERNEL="$MODULE_DIR/vmlinuz"
MODULE="$MODULE_DIR/kernel/drivers/input/misc/uinput.ko.zst"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/g915fix-vm.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/root/build"

CFLAGS=(-O2 -g -std=c11 -Wall -Wextra -D_GNU_SOURCE -Isrc)
cc -static "${CFLAGS[@]}" -o "$WORK/root/g915fix" \
    src/filter.c src/keynames.c src/config.c src/log.c src/g915fix.c -lm ||
    die "static build of the daemon failed (is a static libc installed?)"
cc -static "${CFLAGS[@]}" -o "$WORK/root/proxy_test" tests/proxy_test.c ||
    die "static build of the integration test failed"
cc -static -O2 -Wall -Wextra -o "$WORK/root/init" tests/vm_init.c ||
    die "static build of the VM init failed"

zstd -d -q -o "$WORK/root/uinput.ko" "$MODULE"
(cd "$WORK/root" && find . -print0 | cpio --null -o -H newc 2>/dev/null |
    gzip -9 > "$WORK/initramfs.cpio.gz")

QEMU=(qemu-system-x86_64 -m 768 -smp 2 -nographic -no-reboot
      -kernel "$KERNEL" -initrd "$WORK/initramfs.cpio.gz"
      -append "console=ttyS0 panic=-1 loglevel=4")
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    QEMU+=(-enable-kvm -cpu host)
else
    echo "vm-test: /dev/kvm is not write-accessible; using TCG (slower)"
    QEMU+=(-cpu max)
fi

echo "vm-test: kernel   $KERNEL"
echo "vm-test: uinput   $MODULE"
echo "vm-test: booting a 768 MB VM (no disk, no network)"

set +e
timeout 120 "${QEMU[@]}" 2>&1 | tee "$WORK/console.log"
qemu_status=${PIPESTATUS[0]}
set -e

if grep -q 'VM TEST STATUS: exit 0' "$WORK/console.log"; then
    echo "vm-test: passed"
    exit 0
fi

echo "vm-test: FAILED (qemu exit $qemu_status)" >&2
tail -n 40 "$WORK/console.log" >&2 || true
exit 1
