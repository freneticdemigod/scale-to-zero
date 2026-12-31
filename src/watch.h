#ifndef ZEROD_WATCH_H
#define ZEROD_WATCH_H

#include "cgroup.h"
#include "idle.h"

/*
 * The frozen app's open sockets, which the listener says nothing about. All
 * are borrowed for the length of one freeze and polled through epfd.
 */
struct watch {
	int epfd;		/* -1 while closed */
	int *fds;
	int n, cap;
	pid_t *pids;
	int pids_cap;
	const struct idle *idle;
	const char *refusal;
};

/*
 * Call with the app frozen, so that its fd tables hold still. Returns NULL
 * when the watch is up, else why the app must be thawed instead.
 */
const char *watch_open(struct watch *w, const struct idle *idle,
		       const struct cgroup *cg);

/* Must run before the thaw: our references would hold back FINs. */
void watch_close(struct watch *w);

#endif
