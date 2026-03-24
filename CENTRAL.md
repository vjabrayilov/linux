# SCHED_CENTRAL

`SCHED_CENTRAL` is a custom Linux scheduling class implemented in
[kernel/sched/central.c](/users/vj2267/virt/linux/kernel/sched/central.c).

The current model is:

- one global FIFO queue shared by all CPUs
- each runnable central task stays on that queue while it is runnable
- a CPU pulls an eligible task from the queue
- the task runs for one slice
- on the next reschedule point, that task is rotated to the tail

This is intended for oversubscribed vCPU-style workloads where central FIFO
ordering and short time slices matter more than general-purpose scalability.

## Priority And Selection

- `SCHED_CENTRAL` is placed between RT and fair
- if any central task is runnable, the fair fast path is bypassed
- CPUs only pick central tasks that are allowed by affinity

Relevant code:

- [kernel/sched/central.c](/users/vj2267/virt/linux/kernel/sched/central.c)
- [kernel/sched/core.c](/users/vj2267/virt/linux/kernel/sched/core.c)

## Exposed Knobs

### Scheduling policy

Userspace must set:

```c
sched_setscheduler(pid, SCHED_CENTRAL, &param);
```

The policy number currently used by the test harness is `8`.

### Slice Length

Default slice:

- `500us`

Definition:

- [kernel/sched/central.h](/users/vj2267/virt/linux/kernel/sched/central.h)

Boot-time knob:

- `sched_central_slice_us=<N>`

Runtime knob:

- `/proc/sys/kernel/sched_central_slice_us`

Example:

```bash
echo 100 > /proc/sys/kernel/sched_central_slice_us
```

Notes:

- values are in microseconds
- minimum is `1us`
- the timer is armed as a pinned hard hrtimer

### Debug Logging

Boot-time debug knob:

- `sched_central_debug`

When enabled, the scheduler emits bounded logging for:

- queue enqueue/dequeue events
- central class switch events
- central pick misses
- once-per-second per-CPU timing breakdown for central slice overhead

This is intended for short QEMU debug runs, not production use.

Example:

```bash
CENTRAL_KERNEL_APPEND=sched_central_debug tools/sched-central/run-qemu-test.sh
```

Recommended workflow:

```bash
CENTRAL_KERNEL_APPEND="sched_central_debug sched_central_slice_us=100" \
tools/sched-central/run-qemu-test.sh
```

That gives you:

- the configured central slice in the boot log
- per-task involuntary switch counts from the harness
- aggregate central turnover from the harness
- per-CPU kernel-side timing breakdown from the scheduler

## How Preemption Works

The central slice timer does this:

- starts when a central task becomes current
- expires after `sched_central_slice_us`
- calls `resched_curr()`
- the actual context switch happens at the next schedule point

So a `100us` slice means roughly:

- `10,000` slice endings per second per busy CPU in the ideal case
- with two central tasks sharing one CPU, each task is preempted about
  `5,000` times per second, because the CPU alternates between them

Per-task involuntary switch counts are therefore not the same as total CPU
slice cadence.

## Test Harness

The reproducible harness lives in:

- [tools/sched-central/run-qemu-test.sh](/users/vj2267/virt/linux/tools/sched-central/run-qemu-test.sh)
- [tools/sched-central/central_qemu_init.c](/users/vj2267/virt/linux/tools/sched-central/central_qemu_init.c)

It:

- boots the compiled kernel under QEMU
- runs two `SCHED_CENTRAL` workers on CPU 0
- runs one `SCHED_OTHER` worker on CPU 0
- reports scheduler behavior from inside the guest

## Reported Metrics

### `preemptions/sec[...] <task> involuntary=<N> total=<M>`

Source:

- `/proc/<pid>/status`
- field: `nonvoluntary_ctxt_switches`

Meaning:

- per-task involuntary context switches over the last second
- this is a task metric, not a CPU-wide slice metric

### `preemptions/sec[...] central_total=...`

Meaning:

- sum of the two central workers' involuntary switches for that second
- for one busy CPU, this is the closest harness-side estimate of total central
  slice turnover

### `effective_slice_ns=...`

Meaning:

- `1 second / central_total`
- this is an observed effective per-CPU slice period, including timer delivery
  delay and scheduling overhead

### `sched_central: cpu=... slice_us=... timer_fires=... switches=... slice_starts=...`

Source:

- kernel log, only when `sched_central_debug` is enabled

Meaning:

- `timer_fires`: number of central slice timer expiries in the report window
- `switches`: number of central task-to-task handoffs in the report window
- `slice_starts`: number of times a new central slice was armed in the report window

In a healthy 2-task steady state, these should be close to each other.

### `avg_overshoot_ns=...`

Meaning:

- average timer lateness relative to the configured slice
- computed as:
  - `(actual callback time - slice start time) - configured slice`

This captures how late the timer callback itself arrives.

### `avg_handoff_ns=...`

Meaning:

- average time from timer expiry to the scheduler deciding to switch to the
  next central task

This covers:

- interrupt handling
- `resched_curr()`
- rq locking
- scheduler path up to switch selection

### `avg_start_gap_ns=...`

Meaning:

- average time from the switch decision to the next slice actually being armed

This captures the remaining internal gap inside the central class path between:

- choosing the next task
- starting its new measured slice

### `est_internal_overhead_ns=...`

Meaning:

- `avg_overshoot_ns + avg_handoff_ns + avg_start_gap_ns`

This is the scheduler-side overhead visible to the central class debug
instrumentation. It will usually be smaller than the harness-observed
`effective_slice_ns - configured_slice`, because the harness also sees effects
outside this exact internal timing window.

### `runtime_ns: ...`

Source:

- `/proc/<pid>/schedstat`

Meaning:

- runtime deltas measured only after all workers are ready
- avoids startup skew from policy setup and process bring-up

### `runtime_share: ...`

Meaning:

- percentage split of measured runtime between the two central workers and the
  fair worker during the sampled window

### `gaps: ...`

Meaning:

- count of large user-observed execution gaps in the busy loops
- useful for spotting long stalls or starvation

## Current Caveats

- one global raw-spinlocked queue is simple but not highly scalable
- slice expiry requests reschedule; it does not force an immediate switch at
  the exact timer interrupt boundary
- observed effective slice is always longer than the configured slice because
  interrupt, locking, and context-switch overhead are real
