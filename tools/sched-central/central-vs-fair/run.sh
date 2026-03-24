#!/bin/bash
set -euo pipefail
set -x

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"

CENTRAL_INIT_SRC="$ROOT/tools/sched-central/central-vs-fair/init.c" \
CENTRAL_OUT_DIR="$ROOT/tools/sched-central/out/central-vs-fair" \
CENTRAL_SMP=1 \
"$ROOT/tools/sched-central/run-qemu-test.sh" "$@"
