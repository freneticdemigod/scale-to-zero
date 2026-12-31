#ifndef ZEROD_CGROUP_H
#define ZEROD_CGROUP_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#define CG_PATH 512

struct cgroup {
	char root[CG_PATH];	/* the delegated cgroup we were started in */
	char sup[CG_PATH + 16];	/* zerod and its watchdog */
	char work[CG_PATH + 16];	/* the app */
};

/* Move ourselves to supervisor and create workload. Dies on failure. */
void cg_setup(struct cgroup *cg);

/* Empty and remove both children. Call once the watchdog has gone. */
void cg_teardown(struct cgroup *cg);

int cg_add(const struct cgroup *cg, pid_t pid);

/* Write cgroup.freeze and wait for the kernel to confirm. */
int cg_freeze(const struct cgroup *cg, bool frozen, int timeout_ms);

/* Kill every workload process and wait until none are left. */
void cg_kill(const struct cgroup *cg);

/* Fills *pids (realloc'd as needed) and returns the count, or -1. */
int cg_pids(const struct cgroup *cg, pid_t **pids, int *cap);

/* A workload file holding one number, e.g. memory.current. 0 on error. */
uint64_t cg_value(const struct cgroup *cg, const char *file);

#endif
