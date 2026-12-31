#ifndef ZEROD_DAEMON_H
#define ZEROD_DAEMON_H

#include <stdbool.h>

struct options {
	int port;
	long idle_ms;
	long inflight_ms;
	const char *control;
	bool reclaim;
	char **cmd;
};

/* Runs the app under the daemon; returns the exit status to use. */
int daemon_run(const struct options *opt);

#endif
