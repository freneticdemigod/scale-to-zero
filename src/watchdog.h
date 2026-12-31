#ifndef ZEROD_WATCHDOG_H
#define ZEROD_WATCHDOG_H

#include "cgroup.h"

struct watchdog {
	pid_t pid;
	int pipe_fd;
};

/* A child that thaws the workload if we die, however we die. */
void watchdog_start(struct watchdog *w, const struct cgroup *cg);
void watchdog_stop(struct watchdog *w);

#endif
