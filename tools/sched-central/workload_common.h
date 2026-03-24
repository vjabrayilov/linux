#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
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

#include "workload_defs.h"

#ifndef RB_POWER_OFF
#define RB_POWER_OFF LINUX_REBOOT_CMD_POWER_OFF
#endif

#define NSEC_PER_SEC 1000000000ULL
#define SAMPLE_ITERS 4096ULL
#define GAP_THRESHOLD_NS 50000ULL
#define RUN_SECONDS 3
#define MAX_WORKERS 3

struct shared_state {
	volatile int stop;
	volatile int ready[MAX_WORKERS];
	volatile uint64_t counter[MAX_WORKERS];
	volatile uint64_t gap_count[MAX_WORKERS];
	volatile uint64_t max_gap_ns[MAX_WORKERS];
	volatile int policy_seen[MAX_WORKERS];
	volatile pid_t pid[MAX_WORKERS];
	volatile int cpu_seen[MAX_WORKERS];
};

struct result_snapshot {
	uint64_t counter[MAX_WORKERS];
	uint64_t gap_count[MAX_WORKERS];
	uint64_t max_gap_ns[MAX_WORKERS];
	uint64_t runtime_ns[MAX_WORKERS];
};

static struct shared_state *shared;

static inline int nr_workers(void)
{
	return (int)(sizeof(workload_workers) / sizeof(workload_workers[0]));
}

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

static void worker_loop(int slot, int start_fd)
{
	uint64_t local_counter = 0;
	uint64_t last = 0;
	char token;

	if (read(start_fd, &token, 1) != 1) {
		console_log("%s: failed to wait for start signal: %s\n",
			    workload_workers[slot].name, strerror(errno));
		_exit(90 + slot);
	}

	close(start_fd);

	shared->pid[slot] = getpid();
	shared->policy_seen[slot] = sched_getscheduler(0);
	shared->cpu_seen[slot] = sched_getcpu();
	shared->ready[slot] = 1;

	console_log("%s: pid=%d cpu=%d policy=%d\n",
		    workload_workers[slot].name, getpid(),
		    shared->cpu_seen[slot], shared->policy_seen[slot]);

	last = monotonic_raw_ns();

	while (!shared->stop) {
		local_counter++;

		if ((local_counter & (SAMPLE_ITERS - 1)) != 0)
			continue;

		{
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
	}

	shared->counter[slot] = local_counter;
	_exit(0);
}

static pid_t spawn_worker(int slot, int *start_pipe)
{
	pid_t pid = fork();

	if (pid < 0) {
		console_log("fork(%s) failed: %s\n",
			    workload_workers[slot].name, strerror(errno));
		return -1;
	}

	if (pid == 0) {
		close(start_pipe[1]);
		worker_loop(slot, start_pipe[0]);
	}

	close(start_pipe[0]);
	console_log("spawned %s pid=%d\n", workload_workers[slot].name, pid);
	return pid;
}

static int wait_for_ready(void)
{
	uint64_t deadline = monotonic_raw_ns() + NSEC_PER_SEC;
	int i;

	while (monotonic_raw_ns() < deadline) {
		bool all_ready = true;

		for (i = 0; i < nr_workers(); i++) {
			if (!shared->ready[i]) {
				all_ready = false;
				break;
			}
		}

		if (all_ready)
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
	for (i = 0; i < nr_workers(); i++) {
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
	for (i = 0; i < nr_workers(); i++) {
		delta.counter[i] = end->counter[i] - start->counter[i];
		delta.gap_count[i] = end->gap_count[i] - start->gap_count[i];
		delta.max_gap_ns[i] = end->max_gap_ns[i];
		delta.runtime_ns[i] = end->runtime_ns[i] - start->runtime_ns[i];
	}

	return delta;
}

static void print_runtime_summary(const struct result_snapshot *snap)
{
	uint64_t total = 0;
	int i;

	for (i = 0; i < nr_workers(); i++)
		total += snap->runtime_ns[i];

	console_log("runtime_ns:");
	for (i = 0; i < nr_workers(); i++)
		console_log(" %s=%llu", workload_workers[i].name,
			    (unsigned long long)snap->runtime_ns[i]);
	console_log("\n");

	console_log("runtime_share:");
	for (i = 0; i < nr_workers(); i++) {
		unsigned long long pct = 0;

		if (total)
			pct = (unsigned long long)(snap->runtime_ns[i] * 10000ULL / total);
		console_log(" %s=%3llu.%02llu%%", workload_workers[i].name,
			    pct / 100, pct % 100);
	}
	console_log("\n");
}

static void print_worker_summary(const struct result_snapshot *snap)
{
	int i;

	console_log("workers:");
	for (i = 0; i < nr_workers(); i++) {
		console_log(" %s(pid=%d cpu=%d policy=%d)",
			    workload_workers[i].name,
			    shared->pid[i],
			    shared->cpu_seen[i],
			    shared->policy_seen[i]);
	}
	console_log("\n");

	console_log("gaps:");
	for (i = 0; i < nr_workers(); i++) {
		console_log(" %s=%llu max=%lluns",
			    workload_workers[i].name,
			    (unsigned long long)snap->gap_count[i],
			    (unsigned long long)snap->max_gap_ns[i]);
	}
	console_log("\n");
}

static int classify_result(const struct result_snapshot *snap)
{
	if (CENTRAL_WORKLOAD_KIND == WORKLOAD_SINGLE_CENTRAL) {
		bool ok = shared->policy_seen[0] == SCHED_CENTRAL &&
			  snap->runtime_ns[0] > 0;

		print_runtime_summary(snap);
		print_worker_summary(snap);
		console_log("RESULT: %s - single central task %s.\n",
			    ok ? "PASS" : "FAIL",
			    ok ? "ran" : "did not run correctly");
		return ok ? 0 : 1;
	}

	if (CENTRAL_WORKLOAD_KIND == WORKLOAD_TWO_CENTRAL) {
		uint64_t rt0 = snap->runtime_ns[0];
		uint64_t rt1 = snap->runtime_ns[1];
		uint64_t min_rt = rt0 < rt1 ? rt0 : rt1;
		uint64_t max_rt = rt0 > rt1 ? rt0 : rt1;
		bool ok = shared->policy_seen[0] == SCHED_CENTRAL &&
			  shared->policy_seen[1] == SCHED_CENTRAL &&
			  min_rt > 0 &&
			  max_rt < min_rt * 2;

		print_runtime_summary(snap);
		print_worker_summary(snap);
		console_log("RESULT: %s - two central tasks %s.\n",
			    ok ? "PASS" : "FAIL",
			    ok ? "ran and stayed roughly balanced"
			       : "did not run correctly");
		return ok ? 0 : 1;
	}

	if (CENTRAL_WORKLOAD_KIND == WORKLOAD_CENTRAL_VS_FAIR) {
		uint64_t rt_central = snap->runtime_ns[0];
		uint64_t rt_fair = snap->runtime_ns[1];
		bool ok = shared->policy_seen[0] == SCHED_CENTRAL &&
			  shared->policy_seen[1] == SCHED_OTHER &&
			  rt_central > 0 &&
			  rt_central > rt_fair;

		print_runtime_summary(snap);
		print_worker_summary(snap);
		console_log("RESULT: %s - central versus fair %s.\n",
			    ok ? "PASS" : "FAIL",
			    ok ? "showed central dominance"
			       : "did not show central dominance");
		return ok ? 0 : 1;
	}

	console_log("RESULT: FAIL - unknown workload kind.\n");
	return 1;
}

static void wait_children(pid_t *pids)
{
	int remaining = 0;
	uint64_t deadline = monotonic_raw_ns() + 3 * NSEC_PER_SEC;
	int i;

	for (i = 0; i < nr_workers(); i++) {
		if (pids[i] > 0)
			remaining++;
	}

	while (remaining && monotonic_raw_ns() < deadline) {
		for (i = 0; i < nr_workers(); i++) {
			int status;
			pid_t ret;

			if (pids[i] <= 0)
				continue;

			ret = waitpid(pids[i], &status, WNOHANG);
			if (ret == 0)
				continue;

			if (ret < 0) {
				console_log("child[%d]=%d waitpid failed: %s\n",
					    i, pids[i], strerror(errno));
			} else {
				console_log("child[%d]=%d status=0x%x\n",
					    i, pids[i], status);
			}

			pids[i] = -1;
			remaining--;
		}

		if (remaining)
			usleep(10000);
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
	pid_t pids[MAX_WORKERS] = { -1, -1, -1 };
	struct result_snapshot snap_before;
	struct result_snapshot snap_after;
	struct result_snapshot snap_delta;
	int start_pipe[MAX_WORKERS][2];
	int parent_cpu = online_cpus() > 1 ? 1 : 0;
	int i;
	int rc;

	setup_console();
	console_log("central-init: workload=%s pid=%d online_cpus=%d\n",
		    CENTRAL_WORKLOAD_NAME, getpid(), online_cpus());

	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shared == MAP_FAILED) {
		console_log("mmap failed: %s\n", strerror(errno));
		return 2;
	}

	memset((void *)shared, 0, sizeof(*shared));
	set_affinity_or_die(parent_cpu);
	console_log("central-init: parent pinned to cpu=%d workers=%d\n",
		    parent_cpu, nr_workers());

	for (i = 0; i < nr_workers(); i++) {
		if (pipe(start_pipe[i]) < 0) {
			console_log("pipe[%d] failed: %s\n", i, strerror(errno));
			return 4;
		}
	}

	for (i = 0; i < nr_workers(); i++)
		pids[i] = spawn_worker(i, start_pipe[i]);

	for (i = 0; i < nr_workers(); i++) {
		if (pids[i] < 0) {
			shared->stop = 1;
			wait_children(pids);
			return 3;
		}
	}

	console_log("central-init: assigning affinity and policy\n");
	for (i = 0; i < nr_workers(); i++) {
		set_affinity_pid_or_die(pids[i], workload_workers[i].cpu);
		if (raw_sched_setscheduler_pid(pids[i], workload_workers[i].policy) < 0) {
			console_log("sched_setscheduler(%s) failed: %s\n",
				    workload_workers[i].name, strerror(errno));
			shared->stop = 1;
			wait_children(pids);
			return 5;
		}
	}

	console_log("central-init: releasing workers\n");
	for (i = 0; i < nr_workers(); i++) {
		if (write(start_pipe[i][1], "x", 1) != 1)
			console_log("start signal write[%d] failed: %s\n",
				    i, strerror(errno));
		close(start_pipe[i][1]);
	}

	if (wait_for_ready() < 0)
		console_log("workers did not all report ready within timeout\n");

	snap_before = snapshot_results();
	sleep(RUN_SECONDS);
	snap_after = snapshot_results();
	snap_delta = delta_results(&snap_after, &snap_before);
	shared->stop = 1;
	wait_children(pids);

	rc = classify_result(&snap_delta);

	console_log("central-init: powering off\n");
	sync();
	reboot(RB_POWER_OFF);
	sleep(1);

	return rc;
}
