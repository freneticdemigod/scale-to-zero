#ifndef ZEROD_SOCKETS_H
#define ZEROD_SOCKETS_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/*
 * Called once per distinct TCP socket of the given processes with a borrowed
 * descriptor. Return true to keep it, false to have it closed at once.
 */
typedef bool (*socket_fn)(int fd, uint64_t inode, void *ctx);

/*
 * Returns -1 if some socket could not be borrowed, in which case the caller
 * has not seen everything. Processes and fds that vanish are not errors.
 */
int sockets_visit(const pid_t *pids, int n, socket_fn fn, void *ctx);

struct tcp_stat {
	bool listening;
	int local_port;
	uint64_t rx, tx;	/* bytes; rx also counts the peer's FIN */
	uint32_t segs_in, segs_out;	/* segments carrying data */
	uint32_t rx_ago_ms, tx_ago_ms;
	uint32_t unsent;
};

int tcp_stat(int fd, struct tcp_stat *st);

/* Bytes received that the app has not read yet. */
int tcp_unread(int fd);

#endif
