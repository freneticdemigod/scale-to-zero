#include "server.h"
#include "util.h"

#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define CLIENT_TIMEOUT_NS (5000 * MS_NS)

/* True unless the socket at sa is known to have no listener left. */
static bool in_use(const struct sockaddr_un *sa)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	bool used;

	if (fd < 0)
		die("control socket: %s", strerror(errno));
	used = connect(fd, (const struct sockaddr *)sa, sizeof(*sa)) == 0 ||
	       errno != ECONNREFUSED;
	close(fd);
	return used;
}

int listen_unix(const char *path)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	struct stat st;
	mode_t mask;
	int fd, ret;

	if (strlen(path) >= sizeof(sa.sun_path))
		die("control path too long: %s", path);
	strcpy(sa.sun_path, path);
	/* A socket left by a killed daemon; never remove other files. */
	if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode)) {
		if (in_use(&sa))
			die("control socket %s is in use", path);
		unlink(path);
	}
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		die("control socket %s: %s", path, strerror(errno));
	/* Whoever can connect controls the app: us only, whatever umask. */
	mask = umask(0177);
	ret = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
	umask(mask);
	if (ret < 0 || listen(fd, 16) < 0)
		die("control socket %s: %s", path, strerror(errno));
	return fd;
}

int listen_local_tcp(int port)
{
	struct sockaddr_in sa = {
		.sin_family = AF_INET,
		.sin_port = htons((uint16_t)port),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	int one = 1;

	if (fd < 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
	    bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
	    listen(fd, 64) < 0)
		die("health port %d: %s", port, strerror(errno));
	return fd;
}

void server_init(struct server *s, int epfd, uint32_t tag)
{
	s->epfd = epfd;
	s->tag = tag;
	for (int i = 0; i < MAX_CLIENTS; i++)
		s->clients[i].fd = -1;
}

/*
 * A free slot; when there is none, the one held longest without completing a
 * request, so that silent clients cannot shut everyone else out.
 */
static int take_slot(struct server *s)
{
	int oldest = -1;

	for (int i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = &s->clients[i];

		if (c->fd < 0)
			return i;
		if (!c->waiting && (oldest < 0 ||
				    c->deadline < s->clients[oldest].deadline))
			oldest = i;
	}
	if (oldest >= 0)
		server_drop(s, oldest);
	return oldest;
}

void server_accept(struct server *s, int listen_fd, enum client_kind kind)
{
	int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	int i;

	if (fd < 0) {
		if (errno != EAGAIN && errno != ECONNABORTED)
			warn("accept: %s", strerror(errno));
		return;
	}
	i = take_slot(s);
	if (i >= 0) {
		struct client *c = &s->clients[i];
		struct epoll_event ev = {
			.events = EPOLLIN,
			.data.u32 = s->tag + (uint32_t)i,
		};

		if (epoll_ctl(s->epfd, EPOLL_CTL_ADD, fd, &ev) == 0) {
			c->fd = fd;
			c->kind = kind;
			c->waiting = false;
			c->len = 0;
			c->deadline = now_ns() + CLIENT_TIMEOUT_NS;
			return;
		}
	}
	close(fd);
}

void server_drop(struct server *s, int i)
{
	struct client *c = &s->clients[i];

	if (c->fd < 0)
		return;
	close(c->fd);	/* sole owner, so this also leaves the epoll set */
	c->fd = -1;
	c->waiting = false;
}

bool server_read(struct server *s, int i)
{
	struct client *c = &s->clients[i];
	ssize_t n;

	if (c->fd < 0)
		return false;
	if (c->waiting) {	/* nothing more expected: hangup or junk */
		server_drop(s, i);
		return false;
	}
	n = recv(c->fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len, 0);
	if (n < 0 && errno == EAGAIN)
		return false;
	if (n <= 0) {
		server_drop(s, i);
		return false;
	}
	c->len += (size_t)n;
	c->buf[c->len] = '\0';
	/* A command is one line; an HTTP request ends with an empty one. */
	if (c->kind == CLIENT_CONTROL ? strchr(c->buf, '\n') != NULL :
	    strstr(c->buf, "\r\n\r\n") || strstr(c->buf, "\n\n"))
		return true;
	if (c->len == sizeof(c->buf) - 1)
		server_drop(s, i);
	return false;
}

void server_wait(struct server *s, int i)
{
	struct epoll_event ev = { .data.u32 = s->tag + (uint32_t)i };
	struct client *c = &s->clients[i];

	c->waiting = true;
	/* A client may half-close after its command and still be reading. */
	if (epoll_ctl(s->epfd, EPOLL_CTL_MOD, c->fd, &ev) < 0)
		warn("epoll_ctl mod: %s", strerror(errno));
}

void server_reply(struct server *s, int i, const char *data)
{
	struct client *c = &s->clients[i];
	char sink[512];

	if (c->fd < 0)
		return;
	/* Replies are far smaller than a socket buffer. */
	if (send(c->fd, data, strlen(data), MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
		warn("reply: %s", strerror(errno));
	/* Unread input at close() would turn the FIN into a reset. */
	shutdown(c->fd, SHUT_WR);
	while (recv(c->fd, sink, sizeof(sink), MSG_DONTWAIT) > 0)
		;
	server_drop(s, i);
}

uint64_t server_expire(struct server *s, uint64_t now)
{
	uint64_t next = UINT64_MAX;

	for (int i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = &s->clients[i];

		if (c->fd < 0 || c->waiting)
			continue;
		if (now >= c->deadline)
			server_drop(s, i);
		else if (c->deadline < next)
			next = c->deadline;
	}
	return next;
}
