#define CENTRAL_WORKLOAD_NAME "two-central"
#define CENTRAL_WORKLOAD_KIND WORKLOAD_TWO_CENTRAL
#include "../workload_defs.h"
static const struct worker_desc workload_workers[] = {
	{ "central0", SCHED_CENTRAL, 0 },
	{ "central1", SCHED_CENTRAL, 0 },
};

#include "../workload_common.h"
