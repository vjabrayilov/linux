#define CENTRAL_WORKLOAD_NAME "single-central"
#define CENTRAL_WORKLOAD_KIND WORKLOAD_SINGLE_CENTRAL
#include "../workload_defs.h"
static const struct worker_desc workload_workers[] = {
	{ "central0", SCHED_CENTRAL, 0 },
};

#include "../workload_common.h"
