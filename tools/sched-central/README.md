# SCHED_CENTRAL QEMU Test

Build the kernel first, then run:

```bash
tools/sched-central/run-qemu-test.sh
```

What it does:

- Builds a tiny static initramfs with `/init`
- Boots `arch/x86/boot/bzImage` under QEMU
- Spawns two `SCHED_CENTRAL` workers pinned to CPU 0
- Spawns one `SCHED_OTHER` worker pinned to the same CPU
- Prints `RESULT: PASS` if:
  - both central workers successfully switch to policy `8`
  - both central workers make progress
  - the fair worker is strongly suppressed while the central queue is non-empty
  - the two central workers are roughly balanced
- Prints both per-task and aggregate central preemption rates
- Prints an observed effective aggregate slice in nanoseconds
- Prints runtime deltas and runtime-share percentages after all workers are ready

Useful options:

```bash
CENTRAL_KERNEL_APPEND=sched_central_debug tools/sched-central/run-qemu-test.sh
```

That enables bounded kernel-side central scheduler logging for debug runs.

The test is intentionally simple. It is good for proving that the class is
active and dominant over fair scheduling, not for cycle-accurate slice
validation.
