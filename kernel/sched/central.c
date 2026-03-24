// SPDX-License-Identifier: GPL-2.0
/*
 * Central queue scheduling class
 *
 * A global FIFO runqueue optimized for oversubscribed vCPU threads. Tasks are
 * dispatched from a single queue and preempted by a pinned hrtimer every
 * 500us by default.
 */

#include "sched.h"
#include "central.h"

#ifdef CONFIG_SYSCTL
#include <linux/sysctl.h>
#endif

struct central_rq {
	raw_spinlock_t		lock;
	struct list_head	queue;
	unsigned int		nr_running;
};

struct central_cpu {
	struct hrtimer		slice_timer;
	u64			slice_started;
	u64			dbg_last_expiry_ns;
	u64			dbg_last_switch_ns;
	u64			dbg_timer_fires;
	u64			dbg_switches;
	u64			dbg_self_reslices;
	u64			dbg_slice_starts;
	u64			dbg_overshoot_ns;
	u64			dbg_handoff_ns;
	u64			dbg_start_gap_ns;
	unsigned long		dbg_next_report;
};

static struct central_rq central_rq __cacheline_aligned_in_smp;
static DEFINE_PER_CPU(struct central_cpu, central_pcpu);
static unsigned int sysctl_sched_central_slice_us __read_mostly =
	CENTRAL_SLICE_US_DEFAULT;
static bool sched_central_debug __read_mostly;

#define CENTRAL_EXPERIMENT_NOLOCK 1

#if CENTRAL_EXPERIMENT_NOLOCK
static __always_inline void central_lock(void) { }
static __always_inline void central_unlock(void) { }
#else
static __always_inline void central_lock(void)
{
	raw_spin_lock(&central_rq.lock);
}

static __always_inline void central_unlock(void)
{
	raw_spin_unlock(&central_rq.lock);
}
#endif

static __always_inline bool central_task_runnable(struct task_struct *p)
{
	return READ_ONCE(p->__state) == TASK_RUNNING;
}

static __always_inline u64 central_slice_ns(void)
{
	return (u64)max_t(unsigned int, READ_ONCE(sysctl_sched_central_slice_us),
			  CENTRAL_SLICE_US_MIN) * NSEC_PER_USEC;
}

bool sched_central_runnable(void)
{
	return READ_ONCE(central_rq.nr_running) != 0;
}

static __always_inline struct central_task_data *central_task(struct task_struct *p)
{
	return &p->central;
}

static __always_inline bool central_queued(struct task_struct *p)
{
	return central_task(p)->queued;
}

static __always_inline bool central_running(struct task_struct *p)
{
	return central_task(p)->running_cpu >= 0;
}

static __always_inline void central_enqueue_locked(struct task_struct *p)
{
	list_add_tail(&central_task(p)->run_node, &central_rq.queue);
	central_task(p)->queued = true;
	central_rq.nr_running++;
}

static __always_inline void central_dequeue_locked(struct task_struct *p)
{
	list_del_init(&central_task(p)->run_node);
	central_task(p)->queued = false;
	central_rq.nr_running--;
}

static __always_inline void central_release_locked(struct rq *rq,
						   struct task_struct *p,
						   bool rotate)
{
	if (!central_queued(p))
		return;

	if (central_task(p)->running_cpu != cpu_of(rq))
		return;

	central_task(p)->running_cpu = -1;

	if (rotate && central_task_runnable(p))
		list_move_tail(&central_task(p)->run_node, &central_rq.queue);
}

static bool central_task_allowed_on_cpu(struct task_struct *p, int cpu)
{
	return cpumask_test_cpu(cpu, p->cpus_ptr) && task_allowed_on_cpu(p, cpu);
}

static __always_inline void central_log_event(const char *event,
					      struct task_struct *p)
{
	if (!sched_central_debug)
		return;

	pr_info("sched_central: %s %s[%d] state=%u queued=%d running_cpu=%d nr=%u\n",
		event, p->comm, p->pid, READ_ONCE(p->__state),
		central_queued(p), central_task(p)->running_cpu,
		central_rq.nr_running);
}

static void central_debug_maybe_report(struct rq *rq, struct central_cpu *ccpu)
{
	u64 avg_overshoot_ns;
	u64 avg_handoff_ns;
	u64 avg_start_gap_ns;
	u64 timer_fires;
	u64 switches;
	u64 self_reslices;
	u64 slice_starts;

	if (!sched_central_debug)
		return;

	if (time_before(jiffies, READ_ONCE(ccpu->dbg_next_report)))
		return;

	timer_fires = ccpu->dbg_timer_fires;
	switches = ccpu->dbg_switches;
	self_reslices = ccpu->dbg_self_reslices;
	slice_starts = ccpu->dbg_slice_starts;
	avg_overshoot_ns = timer_fires ? ccpu->dbg_overshoot_ns / timer_fires : 0;
	avg_handoff_ns = switches ? ccpu->dbg_handoff_ns / switches : 0;
	avg_start_gap_ns = slice_starts ? ccpu->dbg_start_gap_ns / slice_starts : 0;

	pr_info("sched_central: cpu=%d slice_us=%llu timer_fires=%llu switches=%llu self_reslices=%llu slice_starts=%llu avg_overshoot_ns=%llu avg_handoff_ns=%llu avg_start_gap_ns=%llu est_internal_overhead_ns=%llu\n",
		cpu_of(rq),
		central_slice_ns() / NSEC_PER_USEC,
		(unsigned long long)timer_fires,
		(unsigned long long)switches,
		(unsigned long long)self_reslices,
		(unsigned long long)slice_starts,
		(unsigned long long)avg_overshoot_ns,
		(unsigned long long)avg_handoff_ns,
		(unsigned long long)avg_start_gap_ns,
		(unsigned long long)(avg_overshoot_ns + avg_handoff_ns +
				     avg_start_gap_ns));

	ccpu->dbg_timer_fires = 0;
	ccpu->dbg_switches = 0;
	ccpu->dbg_self_reslices = 0;
	ccpu->dbg_slice_starts = 0;
	ccpu->dbg_overshoot_ns = 0;
	ccpu->dbg_handoff_ns = 0;
	ccpu->dbg_start_gap_ns = 0;
	ccpu->dbg_next_report = jiffies + HZ;
}

static noinline void central_log_pick_miss(struct rq *rq, struct task_struct *prev)
{
	struct task_struct *p;
	int shown = 0;

	if (!sched_central_debug)
		return;

	pr_info_ratelimited("sched_central: pick miss cpu=%d prev=%s[%d] curr=%s[%d] nr=%u\n",
			    cpu_of(rq), prev->comm, prev->pid,
			    rq->curr->comm, rq->curr->pid, central_rq.nr_running);

	list_for_each_entry(p, &central_rq.queue, central.run_node) {
		pr_info_ratelimited("sched_central: queue[%d] %s[%d] state=%u queued=%d running_cpu=%d allowed=%d\n",
				    shown, p->comm, p->pid, READ_ONCE(p->__state),
				    central_queued(p), central_task(p)->running_cpu,
				    central_task_allowed_on_cpu(p, cpu_of(rq)));
		if (++shown == 8)
			break;
	}
}

static struct task_struct *central_pick_locked(int cpu)
{
	struct task_struct *p;

	list_for_each_entry(p, &central_rq.queue, central.run_node) {
		if (central_running(p))
			continue;
		if (!central_task_allowed_on_cpu(p, cpu))
			continue;

		central_task(p)->running_cpu = cpu;
		return p;
	}

	return NULL;
}

static enum hrtimer_restart central_slice_timer_fn(struct hrtimer *timer)
{
	struct rq *rq = this_rq();
	struct rq_flags rf;
	struct central_cpu *ccpu = this_cpu_ptr(&central_pcpu);

	rq_lock(rq, &rf);
	update_rq_clock(rq);
	if (rq->curr->sched_class == &central_sched_class) {
		u64 now = rq_clock_task(rq);
		u64 ideal = central_slice_ns();
		u64 ran = now - ccpu->slice_started;

		ccpu->dbg_last_expiry_ns = now;
		ccpu->dbg_timer_fires++;
		if (ran > ideal)
			ccpu->dbg_overshoot_ns += ran - ideal;
		resched_curr(rq);
	}
	central_debug_maybe_report(rq, ccpu);
	rq_unlock(rq, &rf);

	return HRTIMER_NORESTART;
}

static void central_start_slice(struct rq *rq, struct task_struct *p)
{
	struct central_cpu *ccpu = per_cpu_ptr(&central_pcpu, cpu_of(rq));

	ccpu->slice_started = rq_clock_task(rq);
	if (sched_central_debug && ccpu->dbg_last_switch_ns &&
	    ccpu->slice_started > ccpu->dbg_last_switch_ns)
		ccpu->dbg_start_gap_ns += ccpu->slice_started - ccpu->dbg_last_switch_ns;
	ccpu->dbg_last_switch_ns = 0;
	ccpu->dbg_slice_starts++;
	p->se.exec_start = ccpu->slice_started;

	hrtimer_start(&ccpu->slice_timer,
		      ns_to_ktime(central_slice_ns()),
		      HRTIMER_MODE_REL_PINNED_HARD);
}

static void enqueue_task_central(struct rq *rq, struct task_struct *p, int flags)
{
	central_lock();
	if (!central_queued(p)) {
		central_enqueue_locked(p);
		central_log_event("enqueue", p);
	}
	central_unlock();
}

static bool dequeue_task_central(struct rq *rq, struct task_struct *p, int flags)
{
	central_lock();
	if (central_queued(p)) {
		central_log_event("dequeue", p);
		central_task(p)->running_cpu = -1;
		central_dequeue_locked(p);
	}
	central_unlock();
	return true;
}

static void yield_task_central(struct rq *rq)
{
	resched_curr(rq);
}

static void wakeup_preempt_central(struct rq *rq, struct task_struct *p, int flags)
{
	/*
	 * Preserve the current central task's slice, but do not let a lower
	 * class keep the CPU once central work becomes runnable.
	 */
	if (rq->curr->sched_class != &central_sched_class)
		resched_curr(rq);
}

static int balance_central(struct rq *rq, struct task_struct *prev, struct rq_flags *rf)
{
	return READ_ONCE(central_rq.nr_running) != 0;
}

static void put_prev_task_central(struct rq *rq, struct task_struct *p,
				  struct task_struct *next)
{
	update_curr_common(rq);

	if (next->sched_class == &central_sched_class)
		return;

	central_lock();
	central_release_locked(rq, p, true);
	central_unlock();
}

static void set_next_task_central(struct rq *rq, struct task_struct *p, bool first)
{
	central_start_slice(rq, p);
}

static struct task_struct *pick_next_task_central(struct rq *rq,
						  struct task_struct *prev)
{
	bool prev_runnable = prev->sched_class == &central_sched_class &&
			     central_task_runnable(prev);
	struct task_struct *next;
	int cpu = cpu_of(rq);

	central_lock();

	if (prev_runnable && !central_queued(prev))
		central_enqueue_locked(prev);

	if (prev_runnable)
		central_release_locked(rq, prev, true);

	next = central_pick_locked(cpu);
	if (!next && central_rq.nr_running)
		central_log_pick_miss(rq, prev);
	central_unlock();

	if (!next)
		return NULL;

	if (unlikely(next == prev)) {
		if (sched_central_debug) {
			struct central_cpu *ccpu = per_cpu_ptr(&central_pcpu, cpu);
			u64 now = rq_clock_task(rq);

			if (ccpu->dbg_last_expiry_ns && now > ccpu->dbg_last_expiry_ns)
				ccpu->dbg_handoff_ns += now - ccpu->dbg_last_expiry_ns;
			ccpu->dbg_last_expiry_ns = 0;
			ccpu->dbg_last_switch_ns = now;
			ccpu->dbg_self_reslices++;
			central_debug_maybe_report(rq, ccpu);
		}
		update_curr_common(rq);
		set_next_task_central(rq, next, true);
		return next;
	}

	if (sched_central_debug) {
		struct central_cpu *ccpu = per_cpu_ptr(&central_pcpu, cpu);
		u64 now = rq_clock_task(rq);

		if (ccpu->dbg_last_expiry_ns && now > ccpu->dbg_last_expiry_ns)
			ccpu->dbg_handoff_ns += now - ccpu->dbg_last_expiry_ns;
		ccpu->dbg_last_expiry_ns = 0;
		ccpu->dbg_last_switch_ns = now;
		ccpu->dbg_switches++;
		central_debug_maybe_report(rq, ccpu);
	}

	put_prev_set_next_task(rq, prev, next);
	return next;
}

#ifdef CONFIG_SMP
static int select_task_rq_central(struct task_struct *p, int cpu, int flags)
{
	if (central_task_allowed_on_cpu(p, cpu))
		return cpu;

	return cpumask_any(p->cpus_ptr);
}

static void migrate_task_rq_central(struct task_struct *p, int new_cpu)
{
	central_task(p)->running_cpu = -1;
}
#endif

static void task_tick_central(struct rq *rq, struct task_struct *p, int queued)
{
	struct central_cpu *ccpu = per_cpu_ptr(&central_pcpu, cpu_of(rq));
	u64 delta = rq_clock_task(rq) - ccpu->slice_started;

	if (delta >= central_slice_ns())
		resched_curr(rq);
}

static void task_fork_central(struct task_struct *p)
{
	INIT_LIST_HEAD(&central_task(p)->run_node);
	central_task(p)->running_cpu = -1;
	central_task(p)->queued = false;
}

static void switched_to_central(struct rq *rq, struct task_struct *p)
{
	bool runnable = task_on_rq_queued(p) && central_task_runnable(p);
	bool enqueued = false;

	central_lock();
	if (runnable && !central_queued(p)) {
		central_enqueue_locked(p);
		enqueued = true;
	}
	if (enqueued)
		central_log_event("switch-enqueue", p);

	if (task_current(rq, p)) {
		central_task(p)->running_cpu = cpu_of(rq);
		central_log_event("switch-current", p);
	}
	central_unlock();

	if (task_current(rq, p)) {
		set_next_task_central(rq, p, false);
		return;
	}

	if (runnable && rq->curr->sched_class != &central_sched_class)
		resched_curr(rq);
}

static void prio_changed_central(struct rq *rq, struct task_struct *p, int oldprio)
{
	if (task_current(rq, p))
		resched_curr(rq);
}

static unsigned int get_rr_interval_central(struct rq *rq, struct task_struct *task)
{
	return max_t(unsigned int, 1, nsecs_to_jiffies(central_slice_ns()));
}

static void update_curr_central(struct rq *rq)
{
	update_curr_common(rq);
}

DEFINE_SCHED_CLASS(central) = {
	.enqueue_task		= enqueue_task_central,
	.dequeue_task		= dequeue_task_central,
	.yield_task		= yield_task_central,
	.wakeup_preempt		= wakeup_preempt_central,
	.pick_next_task		= pick_next_task_central,
	.put_prev_task		= put_prev_task_central,
	.set_next_task		= set_next_task_central,
#ifdef CONFIG_SMP
	.balance		= balance_central,
	.select_task_rq		= select_task_rq_central,
	.migrate_task_rq	= migrate_task_rq_central,
	.set_cpus_allowed	= set_cpus_allowed_common,
#endif
	.task_tick		= task_tick_central,
	.task_fork		= task_fork_central,
	.switched_to		= switched_to_central,
	.prio_changed		= prio_changed_central,
	.get_rr_interval	= get_rr_interval_central,
	.update_curr		= update_curr_central,
};

#ifdef CONFIG_SYSCTL
static int sched_central_handler(const struct ctl_table *table, int write,
				 void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret;
	static DEFINE_MUTEX(mutex);

	mutex_lock(&mutex);
	ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
	if (!ret && write && !READ_ONCE(sysctl_sched_central_slice_us))
		WRITE_ONCE(sysctl_sched_central_slice_us, CENTRAL_SLICE_US_DEFAULT);
	mutex_unlock(&mutex);

	return ret;
}

static struct ctl_table sched_central_sysctls[] = {
	{
		.procname	= "sched_central_slice_us",
		.data		= &sysctl_sched_central_slice_us,
		.maxlen		= sizeof(sysctl_sched_central_slice_us),
		.mode		= 0644,
		.proc_handler	= sched_central_handler,
		.extra1		= SYSCTL_ONE,
		.extra2		= SYSCTL_INT_MAX,
	},
};

static int __init sched_central_sysctl_init(void)
{
	register_sysctl_init("kernel", sched_central_sysctls);
	return 0;
}
late_initcall(sched_central_sysctl_init);
#endif

static int __init sched_central_slice_setup(char *str)
{
	unsigned int slice_us;

	if (!str || kstrtouint(str, 0, &slice_us))
		return 1;

	WRITE_ONCE(sysctl_sched_central_slice_us,
		   max(slice_us, CENTRAL_SLICE_US_MIN));
	return 1;
}
__setup("sched_central_slice_us=", sched_central_slice_setup);

static int __init sched_central_debug_setup(char *str)
{
	sched_central_debug = true;
	return 1;
}
__setup("sched_central_debug", sched_central_debug_setup);

void __init init_sched_central_class(void)
{
	int cpu;

	raw_spin_lock_init(&central_rq.lock);
	INIT_LIST_HEAD(&central_rq.queue);
	central_rq.nr_running = 0;

	for_each_possible_cpu(cpu) {
		struct central_cpu *ccpu = per_cpu_ptr(&central_pcpu, cpu);

		hrtimer_init(&ccpu->slice_timer, CLOCK_MONOTONIC,
			     HRTIMER_MODE_REL_HARD);
		ccpu->slice_timer.function = central_slice_timer_fn;
		ccpu->slice_started = 0;
		ccpu->dbg_last_expiry_ns = 0;
		ccpu->dbg_last_switch_ns = 0;
		ccpu->dbg_timer_fires = 0;
		ccpu->dbg_switches = 0;
		ccpu->dbg_self_reslices = 0;
		ccpu->dbg_slice_starts = 0;
		ccpu->dbg_overshoot_ns = 0;
		ccpu->dbg_handoff_ns = 0;
		ccpu->dbg_start_gap_ns = 0;
		ccpu->dbg_next_report = jiffies + HZ;
	}

	pr_info("sched_central: initialized slice=%lluus\n",
		central_slice_ns() / NSEC_PER_USEC);
}
