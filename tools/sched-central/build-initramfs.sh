#!/bin/bash
set -euo pipefail
set -x

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
INIT_SRC="${CENTRAL_INIT_SRC:-$ROOT/tools/sched-central/central_qemu_init.c}"
OUT_DIR="${CENTRAL_OUT_DIR:-$ROOT/tools/sched-central/out}"
INIT_BIN="$OUT_DIR/init"
INIT_LIST="$OUT_DIR/initramfs.list"
INITRAMFS="$OUT_DIR/initramfs.cpio"

mkdir -p "$OUT_DIR"

gcc -O2 -Wall -Wextra -static -o "$INIT_BIN" "$INIT_SRC"

cat >"$INIT_LIST" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /proc 0555 0 0
dir /sys 0555 0 0
dir /tmp 1777 0 0
file /init $INIT_BIN 0755 0 0
EOF

"$ROOT/usr/gen_init_cpio" "$INIT_LIST" >"$INITRAMFS"

echo "built initramfs: $INITRAMFS" >&2
echo "$INITRAMFS"
