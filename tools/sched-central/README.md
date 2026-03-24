# SCHED_CENTRAL QEMU Workloads

Shared runner:

- [run-qemu-test.sh](/users/vj2267/virt/linux/tools/sched-central/run-qemu-test.sh)
- [build-initramfs.sh](/users/vj2267/virt/linux/tools/sched-central/build-initramfs.sh)

Workloads:

- [single-central/run.sh](/users/vj2267/virt/linux/tools/sched-central/single-central/run.sh)
- [two-central/run.sh](/users/vj2267/virt/linux/tools/sched-central/two-central/run.sh)
- [central-vs-fair/run.sh](/users/vj2267/virt/linux/tools/sched-central/central-vs-fair/run.sh)

Build first:

```bash
make -j$(nproc)
```

Run the single-central self-reslice workload:

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/single-central/run.sh
```

Run the two-central switch workload:

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/two-central/run.sh
```

Run the central-vs-fair interaction workload:

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/central-vs-fair/run.sh
```

What the workload wrappers do:

- compile a tiny static `/init`
- build a workload-specific initramfs
- boot `arch/x86/boot/bzImage` under QEMU with KVM
- pin the workers to CPU 0
- print in-guest runtime and gap summaries
- rely on kernel debug lines for the real scheduler overhead breakdown

The kernel-side line to watch is:

```text
sched_central_ovh: ...
```

See [CENTRAL.md](/users/vj2267/virt/linux/CENTRAL.md) for the exact meaning of
each field.
