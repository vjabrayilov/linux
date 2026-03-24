# SCHED_CENTRAL

`SCHED_CENTRAL` is a custom scheduling class implemented in
[kernel/sched/central.c](/users/vj2267/virt/linux/kernel/sched/central.c)
and integrated into the generic scheduler in
[kernel/sched/core.c](/users/vj2267/virt/linux/kernel/sched/core.c).

## Model

- one global FIFO runqueue
- every runnable central task stays on that queue while runnable
- a CPU pulls an eligible task from the queue
- the task runs for one slice
- on the next reschedule point the task is either:
  - reselected as the same task
  - or switched to the next central task

`SCHED_CENTRAL` sits between RT and fair.

## Exposed Knobs

Policy:

- userspace policy number: `8`
- set with `sched_setscheduler(pid, SCHED_CENTRAL, &param)`

Slice length:

- default: `1000us`
- minimum: `1us`
- boot param: `sched_central_slice_us=<N>`
- runtime sysctl: `/proc/sys/kernel/sched_central_slice_us`

Debug mode:

- boot param: `sched_central_debug`

When `sched_central_debug` is enabled, the kernel prints bounded queue events
and once-per-second overhead summaries.

## Overhead Instrumentation

The overhead work is split across:

- [kernel/sched/central.c](/users/vj2267/virt/linux/kernel/sched/central.c)
- [kernel/sched/core.c](/users/vj2267/virt/linux/kernel/sched/core.c)
- declarations in [kernel/sched/sched.h](/users/vj2267/virt/linux/kernel/sched/sched.h)

The instrumentation is intentionally per-CPU and counter-based only:

- no dynamic allocation
- no per-event printk
- no tracing dependency
- reporting once per second

### What Is Measured

For each CPU, the code measures the path:

1. central slice timer fires
2. timer callback calls `resched_curr()`
3. `__schedule()` entry
4. central class picks the next task
5. either:
   - the same task is reselected and its slice restarts
   - or a real context switch completes to the next task

Two clocks are used on purpose:

- `rq_clock_task(rq)` for slice overshoot relative to the programmed slice
- `local_clock()` for intra-scheduler sub-stage timing inside one schedule pass

That split matters because `rq_clock_task(rq)` is updated at schedule boundaries
and is not fine-grained enough by itself for the internal path breakdown.

## Reported Kernel Metrics

With `sched_central_debug`, the kernel emits lines like:

```text
sched_central_ovh: cpu=0 timer_fires=9757 self=9759 switch=4 avg_overshoot_ns=1070 avg_irq_to_resched_ns=21 avg_resched_to_schedule_ns=1237 avg_schedule_self_ns=43 avg_schedule_switch_ns=1411 avg_pick_to_restart_self_ns=26 avg_pick_to_finish_switch_ns=846 avg_expire_to_restart_self_ns=1273 avg_expire_to_finish_switch_ns=71264
```

Meaning:

- `timer_fires`
  - number of central slice timer expiries in the last report window

- `self`
  - number of self-reslices
  - the same task remained current and immediately started a new slice

- `switch`
  - number of real task-to-task switches that completed after a central pick

- `avg_overshoot_ns`
  - average lateness of the timer callback relative to the requested slice
  - this is the first hard timer-delivery cost

- `avg_irq_to_resched_ns`
  - average time from the timer callback timestamp to the point after
    `resched_curr()`
  - this is usually tiny

- `avg_resched_to_schedule_ns`
  - average time from `resched_curr()` in the timer callback to entry into
    `__schedule()`
  - this captures interrupt return and scheduler entry latency

- `avg_schedule_self_ns`
  - average time spent inside the central pick path when the same task is
    reselected

- `avg_schedule_switch_ns`
  - average time spent inside the central pick path when a different task is
    selected

- `avg_pick_to_restart_self_ns`
  - average time from the central pick decision to the next slice restart for
    a self-reslice

- `avg_pick_to_finish_switch_ns`
  - average time from the central pick decision to `finish_task_switch()` for a
    real switch

- `avg_expire_to_restart_self_ns`
  - end-to-end self-reslice overhead from timer fire to new slice start on the
    same task

- `avg_expire_to_finish_switch_ns`
  - end-to-end switch overhead from timer fire to completed context switch to
    the new task

## How To Read The Numbers

Single-central workload:

- `self` should be near `timer_fires`
- `switch` should stay near zero except for startup and incidental kernel work
- the most important end-to-end number is `avg_expire_to_restart_self_ns`

Two-central workload on one CPU:

- after startup, `switch` should be near `timer_fires`
- `self` should drop near zero
- the most important end-to-end number is `avg_expire_to_finish_switch_ns`

Central-vs-fair workload on one CPU:

- the central task should dominate runtime
- this workload is mainly for checking class interaction and fair leakage, not
  for pure overhead isolation

## Measured Debug Runs

With KVM and `sched_central_slice_us=100`, representative runs on this branch
produced:

Single central task:

- `timer_fires`: about `9639-9759/sec`
- `avg_overshoot_ns`: about `1070-1595`
- `avg_irq_to_resched_ns`: about `21-30`
- `avg_resched_to_schedule_ns`: about `1237-2512`
- `avg_expire_to_restart_self_ns`: about `1273-1909`

Two central tasks on one CPU:

- `timer_fires`: about `9632-9757/sec`
- steady-state `switch`: about `9706-9761/sec`
- `avg_overshoot_ns`: about `1079-1250`
- `avg_irq_to_resched_ns`: about `22-25`
- `avg_resched_to_schedule_ns`: about `1250-2222`
- `avg_pick_to_finish_switch_ns`: about `1284-1469`
- `avg_expire_to_finish_switch_ns`: about `2574-3102`

Those are KVM debug-run numbers, not a guarantee for other hosts.

## Tooling

Shared tooling:

- [tools/sched-central/build-initramfs.sh](/users/vj2267/virt/linux/tools/sched-central/build-initramfs.sh)
- [tools/sched-central/run-qemu-test.sh](/users/vj2267/virt/linux/tools/sched-central/run-qemu-test.sh)
- [tools/sched-central/workload_common.h](/users/vj2267/virt/linux/tools/sched-central/workload_common.h)
- [tools/sched-central/workload_defs.h](/users/vj2267/virt/linux/tools/sched-central/workload_defs.h)

Workloads:

- single central:
  - [tools/sched-central/single-central/init.c](/users/vj2267/virt/linux/tools/sched-central/single-central/init.c)
  - [tools/sched-central/single-central/run.sh](/users/vj2267/virt/linux/tools/sched-central/single-central/run.sh)

- two central:
  - [tools/sched-central/two-central/init.c](/users/vj2267/virt/linux/tools/sched-central/two-central/init.c)
  - [tools/sched-central/two-central/run.sh](/users/vj2267/virt/linux/tools/sched-central/two-central/run.sh)

- central vs fair:
  - [tools/sched-central/central-vs-fair/init.c](/users/vj2267/virt/linux/tools/sched-central/central-vs-fair/init.c)
  - [tools/sched-central/central-vs-fair/run.sh](/users/vj2267/virt/linux/tools/sched-central/central-vs-fair/run.sh)

Each workload wrapper now uses its own output directory under
`tools/sched-central/out/<workload>` so runs do not overwrite each other.

## How To Run

Build the kernel:

```bash
make -j$(nproc)
```

Run single-central self-reslice overhead:

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/single-central/run.sh
```

Run two-central switch overhead:

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/two-central/run.sh
```

Run central-vs-fair interaction:

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/central-vs-fair/run.sh
```

For all three:

- use KVM when available
- keep workloads on one vCPU for overhead isolation
- compare `avg_expire_to_restart_self_ns` against the single-central case
- compare `avg_expire_to_finish_switch_ns` against the two-central case

## Caveats

- startup seconds include one-time noise from init, console, and device bringup
- the first report window is usually noisier than the steady-state windows
- `switch` can be non-zero in the single-central workload because the guest
  still does occasional real switches for kernel/userspace activity
- these debug numbers are designed for comparative scheduler work, not for
  claiming exact cycle-accurate hardware timings
