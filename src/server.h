#ifndef ZEROD_SERVER_H
#define ZEROD_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_CLIENTS 32

/*
 * Clients of the daemon's own sockets. Everything is non-blocking: one slow
 * client must not delay a wake.
 */
enum client_kind { CLIENT_CONTROL, CLIENT_HEALTH };

struct client {
	int fd;			/* -1: free slot */
	enum client_kind kind;
	bool waiting;		/* wants a reply when the freeze completes */
	uint64_t deadline;
	size_t len;
	char buf[2048];
};

struct server {
	int epfd;
	uint32_t tag;		/* epoll tag of client slot 0 */
	struct client clients[MAX_CLIENTS];
};

int listen_unix(const char *path);
int listen_local_tcp(int port);

void server_init(struct server *s, int epfd, uint32_t tag);
void server_accept(struct server *s, int listen_fd, enum client_kind kind);

/* Returns true once a whole request is buffered in clients[i]. */
bool server_read(struct server *s, int i);

/* The reply will come later; until then only a full hangup matters. */
void server_wait(struct server *s, int i);

/* Send, then close the client. */
void server_reply(struct server *s, int i, const char *data);
void server_drop(struct server *s, int i);

/* Drop stuck clients; returns the next deadline or UINT64_MAX. */
uint64_t server_expire(struct server *s, uint64_t now);

#endif
