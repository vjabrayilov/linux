#!/bin/bash
set -euo pipefail
set -x

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
KERNEL_IMAGE="${1:-$ROOT/arch/x86/boot/bzImage}"
INITRAMFS="$("$ROOT/tools/sched-central/build-initramfs.sh")"
KERNEL_APPEND="${CENTRAL_KERNEL_APPEND:-}"
SMP="${CENTRAL_SMP:-2}"

if [[ ! -f "$KERNEL_IMAGE" ]]; then
	echo "kernel image not found: $KERNEL_IMAGE" >&2
	exit 1
fi

qemu-system-x86_64 \
	-no-reboot \
	-display none \
	-monitor none \
	-serial stdio \
	-machine accel=kvm \
	-cpu max \
	-m 1024 \
	-smp "$SMP" \
	-kernel "$KERNEL_IMAGE" \
	-initrd "$INITRAMFS" \
	-append "console=ttyS0 rdinit=/init loglevel=7 nokaslr ${KERNEL_APPEND}"
