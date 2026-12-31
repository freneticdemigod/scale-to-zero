#include "sockets.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <linux/sockios.h>
#include <linux/tcp.h>	/* the libc tcp_info lacks the byte counters */
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <unistd.h>

struct seen {
	uint64_t *inode;
	int n, cap;
};

/* Workers forked from one parent share sockets; visit each only once. */
static bool seen_before(struct seen *s, uint64_t inode)
{
	int lo = 0, hi = s->n;

	while (lo < hi) {
		int mid = (lo + hi) / 2;

		if (s->inode[mid] < inode)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < s->n && s->inode[lo] == inode)
		return true;
	if (s->n == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 64;
		s->inode = xrealloc(s->inode,
				    (size_t)s->cap * sizeof(*s->inode));
	}
	memmove(s->inode + lo + 1, s->inode + lo,
		(size_t)(s->n - lo) * sizeof(*s->inode));
	s->inode[lo] = inode;
	s->n++;
	return false;
}

static bool is_tcp(int fd)
{
	int proto = 0;
	socklen_t len = sizeof(proto);

	return getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &proto, &len) == 0 &&
	       proto == IPPROTO_TCP;
}

static int visit_process(pid_t pid, struct seen *seen, socket_fn fn, void *ctx)
{
	char path[64], link[64];
	struct dirent *e;
	int pidfd, ret = 0;
	DIR *dir;

	snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
	dir = opendir(path);
	if (!dir)	/* exited, or a zombie */
		return errno == ENOENT || errno == ESRCH ? 0 : -1;
	pidfd = pidfd_open(pid, 0);
	if (pidfd < 0) {
		closedir(dir);
		return errno == ESRCH ? 0 : -1;
	}
	while ((e = readdir(dir))) {
		uint64_t inode;
		ssize_t n;
		int fd;

		n = readlinkat(dirfd(dir), e->d_name, link, sizeof(link) - 1);
		if (n < 0)
			continue;
		link[n] = '\0';
		if (strncmp(link, "socket:[", 8) != 0)
			continue;
		inode = strtoull(link + 8, NULL, 10);
		if (seen_before(seen, inode))
			continue;
		fd = pidfd_getfd(pidfd, atoi(e->d_name), 0);
		if (fd < 0) {
			if (errno != EBADF && errno != ESRCH)
				ret = -1;
			continue;
		}
		if (!is_tcp(fd) || !fn(fd, inode, ctx))
			close(fd);
	}
	close(pidfd);
	closedir(dir);
	return ret;
}

int sockets_visit(const pid_t *pids, int n, socket_fn fn, void *ctx)
{
	struct seen seen = { 0 };
	int ret = 0;

	for (int i = 0; i < n; i++)
		if (visit_process(pids[i], &seen, fn, ctx) < 0)
			ret = -1;
	free(seen.inode);
	return ret;
}

/*
 * Only reads that leave the socket untouched belong here: it is the app's
 * socket, so no SO_ERROR (clears the error) and no recv.
 */
int tcp_stat(int fd, struct tcp_stat *st)
{
	struct sockaddr_storage addr;
	socklen_t alen = sizeof(addr);
	struct tcp_info ti;
	socklen_t len = sizeof(ti);
	int listening = 0;
	socklen_t llen = sizeof(listening);

	memset(st, 0, sizeof(*st));
	memset(&ti, 0, sizeof(ti));
	if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &llen) < 0 ||
	    getsockname(fd, (struct sockaddr *)&addr, &alen) < 0 ||
	    getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &len) < 0)
		return -1;
	st->listening = listening;
	/* sin_port and sin6_port are at the same offset */
	st->local_port = ntohs(((struct sockaddr_in *)&addr)->sin_port);
	st->rx = ti.tcpi_bytes_received;
	st->tx = ti.tcpi_bytes_sent;
	st->segs_in = ti.tcpi_data_segs_in;
	st->segs_out = ti.tcpi_data_segs_out;
	st->rx_ago_ms = ti.tcpi_last_data_recv;
	st->tx_ago_ms = ti.tcpi_last_data_sent;
	st->unsent = ti.tcpi_notsent_bytes;
	return 0;
}

int tcp_unread(int fd)
{
	int n = 0;

	if (ioctl(fd, SIOCINQ, &n) < 0)
		return 0;	/* listening sockets have no receive queue */
	return n;
}
