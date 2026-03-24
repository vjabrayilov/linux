#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#ifndef _TOOLS_SCHED_CENTRAL_WORKLOAD_DEFS_H
#define _TOOLS_SCHED_CENTRAL_WORKLOAD_DEFS_H

#include <sched.h>

#ifndef SCHED_CENTRAL
#define SCHED_CENTRAL 8
#endif

enum central_workload_kind {
	WORKLOAD_SINGLE_CENTRAL = 1,
	WORKLOAD_TWO_CENTRAL = 2,
	WORKLOAD_CENTRAL_VS_FAIR = 3,
};

struct worker_desc {
	const char *name;
	int policy;
	int cpu;
};

#endif
