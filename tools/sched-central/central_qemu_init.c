#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SCHED_CENTRAL
#define SCHED_CENTRAL 8
#endif

#ifndef RB_POWER_OFF
#define RB_POWER_OFF LINUX_REBOOT_CMD_POWER_OFF
#endif

#define NSEC_PER_SEC 1000000000ULL
#define RUN_SECONDS 2
#define SAMPLE_ITERS 4096ULL
#define GAP_THRESHOLD_NS 50000ULL
#define PREEMPT_SAMPLES 3
#define NR_WORKERS 1

struct shared_state {
	volatile int stop;
	volatile int ready[NR_WORKERS];
	volatile uint64_t counter[NR_WORKERS];
	volatile uint64_t gap_count[NR_WORKERS];
	volatile uint64_t max_gap_ns[NR_WORKERS];
	volatile int policy_seen[NR_WORKERS];
	volatile pid_t pid[NR_WORKERS];
	volatile int cpu_seen[NR_WORKERS];
};

struct result_snapshot {
	uint64_t counter[NR_WORKERS];
	uint64_t gap_count[NR_WORKERS];
	uint64_t max_gap_ns[NR_WORKERS];
	uint64_t runtime_ns[NR_WORKERS];
};

struct preempt_sample {
	long long per_task[NR_WORKERS];
	long long total[NR_WORKERS];
};

static struct shared_state *shared;

static void console_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vdprintf(STDOUT_FILENO, fmt, ap);
	va_end(ap);
}

static uint64_t monotonic_raw_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) < 0) {
		console_log("clock_gettime failed: %s\n", strerror(errno));
		_exit(125);
	}

	return (uint64_t)ts.tv_sec * NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
}

static int raw_sched_setscheduler_pid(pid_t pid, int policy)
{
	struct sched_param param = { .sched_priority = 0 };

	return syscall(SYS_sched_setscheduler, pid, policy, &param);
}

static void set_affinity_pid_or_die(pid_t pid, int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);

	if (sched_setaffinity(pid, sizeof(mask), &mask) < 0) {
		console_log("sched_setaffinity(pid=%d cpu=%d) failed: %s\n",
			    pid, cpu, strerror(errno));
		_exit(126);
	}
}

static void set_affinity_or_die(int cpu)
{
	set_affinity_pid_or_die(0, cpu);
}

static int online_cpus(void)
{
	long nr = sysconf(_SC_NPROCESSORS_ONLN);

	return nr > 0 ? (int)nr : 1;
}

static void worker_loop(int slot, int start_fd, const char *name)
{
	uint64_t local_counter = 0;
	uint64_t last = 0;
	char token;

	if (read(start_fd, &token, 1) != 1) {
		console_log("%s: failed to wait for start signal: %s\n",
			    name, strerror(errno));
		_exit(90 + slot);
	}

	close(start_fd);

	shared->pid[slot] = getpid();
	shared->policy_seen[slot] = sched_getscheduler(0);
	shared->cpu_seen[slot] = sched_getcpu();
	shared->ready[slot] = 1;

	console_log("%s: pid=%d cpu=%d policy=%d\n",
		    name, getpid(), shared->cpu_seen[slot], shared->policy_seen[slot]);

	last = monotonic_raw_ns();

	while (!shared->stop) {
		local_counter++;

		if ((local_counter & (SAMPLE_ITERS - 1)) != 0)
			continue;

		uint64_t now = monotonic_raw_ns();
		uint64_t delta = now - last;

		last = now;
		shared->counter[slot] = local_counter;

		if (delta > GAP_THRESHOLD_NS) {
			shared->gap_count[slot]++;
			if (delta > shared->max_gap_ns[slot])
				shared->max_gap_ns[slot] = delta;
		}
	}

	shared->counter[slot] = local_counter;
	_exit(0);
}

static pid_t spawn_worker(int slot, int *start_pipe, const char *name)
{
	pid_t pid = fork();

	if (pid < 0) {
		console_log("fork(%s) failed: %s\n", name, strerror(errno));
		return -1;
	}

	if (pid == 0) {
		close(start_pipe[1]);
		worker_loop(slot, start_pipe[0], name);
	}

	close(start_pipe[0]);

	console_log("spawned %s pid=%d\n", name, pid);
	return pid;
}

static int wait_for_ready(void)
{
	uint64_t deadline = monotonic_raw_ns() + NSEC_PER_SEC;

	while (monotonic_raw_ns() < deadline) {
		if (shared->ready[0])
			return 0;
		usleep(1000);
	}

	return -1;
}

static uint64_t read_schedstat_runtime_ns(pid_t pid)
{
	char path[64];
	FILE *fp;
	unsigned long long runtime = 0;

	if (pid <= 0)
		return 0;

	snprintf(path, sizeof(path), "/proc/%d/schedstat", pid);
	fp = fopen(path, "r");
	if (!fp)
		return 0;

	if (fscanf(fp, "%llu", &runtime) != 1)
		runtime = 0;

	fclose(fp);
	return runtime;
}

static struct result_snapshot snapshot_results(void)
{
	struct result_snapshot snap;
	int i;

	memset(&snap, 0, sizeof(snap));

	for (i = 0; i < NR_WORKERS; i++) {
		snap.counter[i] = shared->counter[i];
		snap.gap_count[i] = shared->gap_count[i];
		snap.max_gap_ns[i] = shared->max_gap_ns[i];
		snap.runtime_ns[i] = read_schedstat_runtime_ns(shared->pid[i]);
	}

	return snap;
}

static struct result_snapshot delta_results(const struct result_snapshot *end,
					    const struct result_snapshot *start)
{
	struct result_snapshot delta;
	int i;

	memset(&delta, 0, sizeof(delta));

	for (i = 0; i < NR_WORKERS; i++) {
		delta.counter[i] = end->counter[i] - start->counter[i];
		delta.gap_count[i] = end->gap_count[i] - start->gap_count[i];
		delta.max_gap_ns[i] = end->max_gap_ns[i];
		delta.runtime_ns[i] = end->runtime_ns[i] - start->runtime_ns[i];
	}

	return delta;
}

static void print_runtime_summary(const struct result_snapshot *snap)
{
	uint64_t rt0 = snap->runtime_ns[0];
	uint64_t rt_total = rt0;
	unsigned long long c0_pct = 0;

	if (rt_total) {
		c0_pct = (unsigned long long)(rt0 * 10000ULL / rt_total);
	}

	console_log("runtime_share: central0= %llu.%02llu%%\n",
		    c0_pct / 100, c0_pct % 100);
}

static int classify_result(const struct result_snapshot *snap)
{
	uint64_t c0 = snap->counter[0];
	uint64_t rt0 = snap->runtime_ns[0];
	bool policies_ok = shared->policy_seen[0] == SCHED_CENTRAL;
	bool central_made_progress = rt0 > 0;

	console_log("summary: central0=%llu\n", (unsigned long long)c0);
	console_log("runtime_ns: central0=%llu\n", (unsigned long long)rt0);
	print_runtime_summary(snap);
	console_log("worker: central0 pid=%d cpu=%d policy=%d\n",
		    shared->pid[0], shared->cpu_seen[0], shared->policy_seen[0]);
	console_log("gaps: c0=%llu max=%lluns\n",
		    (unsigned long long)snap->gap_count[0],
		    (unsigned long long)snap->max_gap_ns[0]);

	if (policies_ok && central_made_progress) {
		console_log("RESULT: PASS - single SCHED_CENTRAL task is active.\n");
		return 0;
	}

	console_log("RESULT: FAIL - ");
	if (!policies_ok)
		console_log("policy assignment mismatch ");
	if (!central_made_progress)
		console_log("central task made no progress ");
	console_log("\n");
	return 1;
}

static long long read_status_field(pid_t pid, const char *field)
{
	char path[64];
	char line[256];
	FILE *fp;
	long long value = -1;

	if (pid <= 0)
		return -1;

	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	fp = fopen(path, "r");
	if (!fp)
		return -1;

	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, field, strlen(field)) != 0)
			continue;
		value = atoll(strchr(line, ':') + 1);
		break;
	}

	fclose(fp);
	return value;
}

static void report_preemptions_per_second(void)
{
	long long prev[3];
	struct preempt_sample samples[PREEMPT_SAMPLES];
	long long sum_central = 0;
	int i;
	int sec;

	memset(samples, 0, sizeof(samples));

	for (i = 0; i < NR_WORKERS; i++)
		prev[i] = read_status_field(shared->pid[i], "nonvoluntary_ctxt_switches");

	for (sec = 0; sec < PREEMPT_SAMPLES; sec++) {
		sleep(1);

		for (i = 0; i < NR_WORKERS; i++) {
			long long now = read_status_field(shared->pid[i], "nonvoluntary_ctxt_switches");
			long long delta = (now >= 0 && prev[i] >= 0) ? now - prev[i] : -1;
			const char *name = "central0";

			console_log("preemptions/sec[%d] %s pid=%d involuntary=%lld total=%lld\n",
				    sec + 1, name, shared->pid[i], delta, now);
			samples[sec].per_task[i] = delta;
			samples[sec].total[i] = now;
			prev[i] = now;
		}

		{
			long long central_total = 0;
			long long effective_slice_ns = -1;

			if (samples[sec].per_task[0] > 0)
				central_total += samples[sec].per_task[0];

			if (central_total > 0)
				effective_slice_ns = (long long)(NSEC_PER_SEC / (uint64_t)central_total);

			console_log("preemptions/sec[%d] central_total=%lld effective_slice_ns=%lld\n",
				    sec + 1, central_total, effective_slice_ns);

			if (central_total > 0)
				sum_central += central_total;
		}
	}

	if (PREEMPT_SAMPLES > 0) {
		long long avg_central = sum_central / PREEMPT_SAMPLES;
		long long avg_effective_slice_ns = avg_central > 0 ?
			(long long)(NSEC_PER_SEC / (uint64_t)avg_central) : -1;

		console_log("preemptions/avg central_total=%lld effective_slice_ns=%lld\n",
			    avg_central, avg_effective_slice_ns);
	}
}

static void wait_children(pid_t *pids, size_t nr)
{
	size_t i;
	size_t remaining = 0;
	uint64_t deadline = monotonic_raw_ns() + 3 * NSEC_PER_SEC;

	for (i = 0; i < nr; i++) {
		if (pids[i] > 0)
			remaining++;
	}

	while (remaining && monotonic_raw_ns() < deadline) {
		for (i = 0; i < nr; i++) {
			int status;
			pid_t ret;

			if (pids[i] <= 0)
				continue;

			ret = waitpid(pids[i], &status, WNOHANG);
			if (ret == 0)
				continue;

			if (ret < 0) {
				console_log("child[%zu]=%d waitpid failed: %s\n",
					    i, pids[i], strerror(errno));
			} else {
				console_log("child[%zu]=%d status=0x%x\n",
					    i, pids[i], status);
			}

			pids[i] = -1;
			remaining--;
		}

		if (remaining)
			usleep(10000);
	}

	for (i = 0; i < nr; i++) {
		if (pids[i] > 0)
			console_log("child[%zu]=%d did not exit before timeout\n", i, pids[i]);
	}
}

static void mount_or_warn(const char *src, const char *target,
			  const char *type, unsigned long flags)
{
	if (mount(src, target, type, flags, "") < 0)
		console_log("mount %s on %s failed: %s\n",
			    type, target, strerror(errno));
}

static void setup_console(void)
{
	int fd;

	mkdir("/dev", 0755);
	mkdir("/proc", 0555);
	mkdir("/sys", 0555);
	mkdir("/tmp", 01777);

	mount_or_warn("devtmpfs", "/dev", "devtmpfs", 0);
	mount_or_warn("proc", "/proc", "proc", 0);
	mount_or_warn("sysfs", "/sys", "sysfs", 0);

	fd = open("/dev/console", O_RDWR);
	if (fd >= 0) {
		dup2(fd, STDIN_FILENO);
		dup2(fd, STDOUT_FILENO);
		dup2(fd, STDERR_FILENO);
		if (fd > STDERR_FILENO)
			close(fd);
	}
}

int main(void)
{
	pid_t pids[NR_WORKERS] = { -1 };
	struct result_snapshot snap_before;
	struct result_snapshot snap_after;
	struct result_snapshot snap_delta;
	int start_pipe[NR_WORKERS][2];
	int i;
	int worker_cpu = 0;
	int parent_cpu = 0;
	int rc;

	setup_console();
	console_log("central-init: booted pid=%d online_cpus=%d\n",
		    getpid(), online_cpus());

	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shared == MAP_FAILED) {
		console_log("mmap failed: %s\n", strerror(errno));
		return 2;
	}

	memset((void *)shared, 0, sizeof(*shared));
	set_affinity_or_die(parent_cpu);
	console_log("central-init: parent pinned to cpu=%d workers on cpu=%d\n",
		    parent_cpu, worker_cpu);

	for (i = 0; i < NR_WORKERS; i++) {
		if (pipe(start_pipe[i]) < 0) {
			console_log("pipe[%d] failed: %s\n", i, strerror(errno));
			return 4;
		}
	}

	pids[0] = spawn_worker(0, start_pipe[0], "central0");

	if (pids[0] < 0) {
		shared->stop = 1;
		wait_children(pids, NR_WORKERS);
		return 3;
	}

	console_log("central-init: assigning affinity\n");
	set_affinity_pid_or_die(pids[0], worker_cpu);
	console_log("central-init: central0 affinity assigned\n");

	console_log("central-init: assigning policies\n");
	if (raw_sched_setscheduler_pid(pids[0], SCHED_CENTRAL) < 0) {
		console_log("parent policy assignment failed: %s\n", strerror(errno));
		shared->stop = 1;
		wait_children(pids, NR_WORKERS);
		return 5;
	}
	console_log("central-init: policies assigned\n");

	console_log("central-init: releasing workers\n");
	for (i = 0; i < NR_WORKERS; i++) {
		if (write(start_pipe[i][1], "x", 1) != 1)
			console_log("start signal write[%d] failed: %s\n", i, strerror(errno));
		close(start_pipe[i][1]);
	}
	console_log("central-init: workers released\n");

	if (wait_for_ready() < 0)
		console_log("workers did not all report ready within timeout\n");

	snap_before = snapshot_results();
	report_preemptions_per_second();
	sleep(RUN_SECONDS);
	snap_after = snapshot_results();
	snap_delta = delta_results(&snap_after, &snap_before);
	shared->stop = 1;
	wait_children(pids, NR_WORKERS);

	rc = classify_result(&snap_delta);

	console_log("central-init: powering off\n");
	sync();
	reboot(RB_POWER_OFF);
	sleep(1);

	return rc;
}
