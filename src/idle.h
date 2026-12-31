#ifndef ZEROD_IDLE_H
#define ZEROD_IDLE_H

#include "cgroup.h"
#include "sockets.h"

#include <stdbool.h>
#include <stdint.h>

struct conn_stat {
	uint64_t inode, rx, tx;
	uint32_t segs_in, segs_out;
	bool pending;		/* a request awaits its response */
};

struct idle {
	int port;
	long inflight_ms;
	struct conn_stat *prev, *cur;	/* both sorted by inode */
	int nprev, ncur, cap;
	uint64_t cpu_usec, sampled;
	pid_t *pids;
	int pids_cap;

	/*
	 * The app's listening socket, borrowed and held. -1 until found. Its
	 * epoll registration is dropped with it by the on_drop callback.
	 */
	int listener;
	uint64_t listener_inode;
	void (*on_listener)(void *ctx, int fd);
	void (*on_drop)(void *ctx, int fd);
	void *ctx;

	bool active, inflight;	/* results of the last sample */
	bool listener_seen;
	bool blind;		/* last visit was incomplete */
};

/* True if a request on this connection still awaits its response. */
bool idle_inflight(const struct idle *id, uint64_t inode,
		   const struct tcp_stat *st);

void idle_sample(struct idle *id, const struct cgroup *cg);
void idle_drop_listener(struct idle *id);

#endif
