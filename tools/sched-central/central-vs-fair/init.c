#define CENTRAL_WORKLOAD_NAME "central-vs-fair"
#define CENTRAL_WORKLOAD_KIND WORKLOAD_CENTRAL_VS_FAIR
#include "../workload_defs.h"
static const struct worker_desc workload_workers[] = {
	{ "central0", SCHED_CENTRAL, 0 },
	{ "fair0", SCHED_OTHER, 0 },
};

#include "../workload_common.h"
