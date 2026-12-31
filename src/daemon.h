#ifndef ZEROD_DAEMON_H
#define ZEROD_DAEMON_H

#include <stdbool.h>

enum prefetch_mode { PREFETCH_NONE, PREFETCH_BEFORE, PREFETCH_DURING };

struct options {
	int port;
	long idle_ms;
	long inflight_ms;
	const char *control;
	int health_port;	/* 0 = none */
	long max_freeze_ms;	/* 0 = off */
	bool reclaim;
	enum prefetch_mode prefetch;
	int prefetch_threads;
	char **cmd;
};

/* Runs the app under the daemon; returns the exit status to use. */
int daemon_run(const struct options *opt);

#endif
