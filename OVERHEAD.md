# SCHED_CENTRAL Overhead Notes

These notes compare the debug overhead runs on
`exp/central-overhead-instrumentation` with:

- KVM
- `sched_central_debug`
- `sched_central_slice_us=100`
- one guest CPU

Commands used:

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/two-central/run.sh
```

```bash
CENTRAL_KERNEL_APPEND='sched_central_debug sched_central_slice_us=100' \
tools/sched-central/central-vs-fair/run.sh
```

## What The Fields Mean

The important kernel debug line is:

```text
sched_central_ovh: ...
```

Key fields:

- `timer_fires`
  - number of central slice timer expiries per second

- `self`
  - same-task reselections

- `switch`
  - real task-to-task switches that completed after a central pick

- `avg_overshoot_ns`
  - timer callback lateness relative to the requested slice

- `avg_irq_to_resched_ns`
  - timer callback to after `resched_curr()`

- `avg_resched_to_schedule_ns`
  - `resched_curr()` to entry into `__schedule()`

- `avg_schedule_self_ns`
  - central class pick cost for a same-task reselection

- `avg_schedule_switch_ns`
  - central class pick cost for a real switch

- `avg_pick_to_restart_self_ns`
  - pick decision to next slice restart for self-reslice

- `avg_pick_to_finish_switch_ns`
  - pick decision to completed context switch

- `avg_expire_to_restart_self_ns`
  - end-to-end timer-fire to restarted slice on the same task

- `avg_expire_to_finish_switch_ns`
  - end-to-end timer-fire to completed context switch onto a different task

## Two Central Tasks

Representative steady-state lines:

```text
[2.574899] ... timer_fires=9729 self=0 switch=9733 avg_overshoot_ns=1113 avg_irq_to_resched_ns=22 avg_resched_to_schedule_ns=1909 avg_schedule_switch_ns=46 avg_pick_to_finish_switch_ns=1342 avg_expire_to_finish_switch_ns=2809
[3.574969] ... timer_fires=9759 self=0 switch=9762 avg_overshoot_ns=1069 avg_irq_to_resched_ns=21 avg_resched_to_schedule_ns=1240 avg_schedule_switch_ns=43 avg_pick_to_finish_switch_ns=1274 avg_expire_to_finish_switch_ns=2553
```

Interpretation:

- almost every timer fire becomes a real central-to-central switch
- effective aggregate cadence is about `9.7k/sec`, so about `102-103us`
- central pick logic itself is tiny:
  - about `43-46ns`
- most of the switch overhead is:
  - `resched_curr()` to `__schedule()`: about `1.24-1.91us`
  - pick to completed switch: about `1.27-1.34us`
- end-to-end timer-fire to completed switch:
  - about `2.55-2.81us`

Practical reading:

- this is the clean steady-state cost of the real round-robin switch path
- the central class logic is not the bottleneck
- the cost is dominated by generic scheduler entry and switch tail

## Central Versus Fair

Representative lines:

```text
[1.550603] ... timer_fires=9265 self=9265 switch=1 avg_overshoot_ns=1073 avg_irq_to_resched_ns=21 avg_resched_to_schedule_ns=7381 avg_schedule_self_ns=43 avg_schedule_switch_ns=173 avg_pick_to_restart_self_ns=29 avg_pick_to_finish_switch_ns=1961 avg_expire_to_restart_self_ns=1279 avg_expire_to_finish_switch_ns=51017354
[2.551603] ... timer_fires=9273 self=9273 switch=1 avg_overshoot_ns=1064 avg_irq_to_resched_ns=21 avg_resched_to_schedule_ns=17648 avg_schedule_self_ns=43 avg_schedule_switch_ns=180 avg_pick_to_restart_self_ns=28 avg_pick_to_finish_switch_ns=1946 avg_expire_to_restart_self_ns=1273 avg_expire_to_finish_switch_ns=51037181
[3.552603] ... timer_fires=9274 self=9273 switch=1 avg_overshoot_ns=1060 avg_irq_to_resched_ns=21 avg_resched_to_schedule_ns=6677 avg_schedule_self_ns=43 avg_schedule_switch_ns=121 avg_pick_to_restart_self_ns=28 avg_pick_to_finish_switch_ns=1791 avg_expire_to_restart_self_ns=1272 avg_expire_to_finish_switch_ns=50998283
```

Runtime summary:

```text
runtime_ns: central0=2850010649 fair0=149831673
runtime_share: central0=95.00% fair0=4.99%
```

Interpretation:

- central dominates runtime, which is correct
- the steady-state path is almost entirely self-reslice:
  - `self ~= timer_fires`
  - `switch ~= 1/sec`
- the useful overhead number here is:
  - `avg_expire_to_restart_self_ns ~= 1272-1279ns`

The huge `avg_expire_to_finish_switch_ns ~= 51ms` is not a steady-state switch
cost. It is inflated because:

- there is only about one real switch per reporting window
- that switch is not the normal central round-robin path
- it reflects a rare transition involving the fair task or teardown/startup work

So for `central-vs-fair`, do not use `avg_expire_to_finish_switch_ns` as the
main scheduler cost number. Use:

- `avg_expire_to_restart_self_ns`
- runtime dominance of central over fair

## Side-By-Side Comparison

Two-central steady state:

- `timer_fires`: about `9729-9759/sec`
- `self`: `0`
- `switch`: about `9733-9762/sec`
- `avg_expire_to_finish_switch_ns`: about `2553-2809ns`

Central-vs-fair steady state:

- `timer_fires`: about `9265-9274/sec`
- `self`: about `9265-9273/sec`
- `switch`: about `1/sec`
- `avg_expire_to_restart_self_ns`: about `1272-1279ns`

What that tells us:

- switching between two central tasks costs about `2.6us` end-to-end
- keeping the same central task and restarting its slice costs about `1.27us`
- the extra cost of a real central-to-central handoff is therefore roughly:
  - `2.6us - 1.27us ~= 1.3us`

That aligns with the `avg_pick_to_finish_switch_ns` numbers from the
two-central run.

## Main Takeaway

For this implementation on KVM at `100us`:

- timer-delivery overshoot is about `1.06-1.11us`
- self-reslice end-to-end cost is about `1.27us`
- real central-to-central switch end-to-end cost is about `2.55-2.81us`
- the extra cost of switching to a different task is about `1.3us`
- the central class decision logic itself is very small, on the order of
  `40-60ns`

The dominant overheads are in:

- timer delivery
- generic scheduler entry
- context-switch tail


## Sample Analysis

What each field means in the two-central workload:

  - timer_fires=9729/9759
      - the central slice hrtimer fired about 9.7k/sec
      - ideal for 100us is 10k/sec
      - so effective aggregate cadence is about 102-103us
  - self=0
      - after startup, the same task is not being reselected
      - that is what you want with two runnable central tasks on one CPU
  - switch=9733/9762
      - almost every timer fire turns into a real task-to-task switch
      - also what you want
  - avg_overshoot_ns=1113/1069
      - timer callback arrives about 1.1us late on average
      - this is pure timer-delivery slop relative to the requested 100us
  - avg_irq_to_resched_ns=22/21
      - inside the timer callback, time from the timestamp to after resched_curr()
      - basically negligible
  - avg_resched_to_schedule_ns=1909/1240
      - time from resched_curr() in the timer interrupt to entry into __schedule()
      - this is the biggest generic scheduler-entry cost in the path
  - avg_schedule_switch_ns=46/43
      - time spent in the central pick path itself deciding the next task
      - the class logic is cheap
  - avg_pick_to_finish_switch_ns=1342/1274
      - time from “central picked the next task” to completed context switch
      - this is the real switch-tail cost
  - avg_expire_to_finish_switch_ns=2809/2553
      - end-to-end time from timer fire to finished switch onto the next task
      - this is the main overhead number for the two-task case

  The clean steady-state interpretation is:

  - timer lateness: about 1.07-1.11us
  - interrupt-to-schedule entry: about 1.24-1.91us
  - central class pick logic: about 0.04-0.05us
  - post-pick switch tail: about 1.27-1.34us
  - total timer-fire to completed switch: about 2.55-2.81us

