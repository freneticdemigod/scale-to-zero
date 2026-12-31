#ifndef ZEROD_RECLAIM_H
#define ZEROD_RECLAIM_H

#include "cgroup.h"

#include <stdbool.h>
#include <stdint.h>

/* Pushes the workload's memory out one bounded chunk per step. */
struct reclaim {
	bool active;
	uint64_t before, asked, start;
	int stalls;
};

void reclaim_start(struct reclaim *r, const struct cgroup *cg);

/* Returns true, having logged the result, when there is nothing more. */
bool reclaim_step(struct reclaim *r, const struct cgroup *cg);

#endif
