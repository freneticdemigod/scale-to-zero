#include "watch.h"
#include "util.h"

#include <poll.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <unistd.h>

static bool add(struct watch *w, int fd)
{
	struct epoll_event ev = { .events = EPOLLIN | EPOLLRDHUP };

	if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
		w->refusal = "watch_failed";
		return false;
	}
	if (w->n == w->cap) {
		w->cap = w->cap ? w->cap * 2 : 64;
		w->fds = xrealloc(w->fds, (size_t)w->cap * sizeof(*w->fds));
	}
	w->fds[w->n++] = fd;
	return true;
}

static bool watch_socket(int fd, uint64_t inode, void *ctx)
{
	struct watch *w = ctx;
	struct pollfd p = { .fd = fd, .events = POLLIN | POLLRDHUP };
	struct tcp_stat st;

	if (w->refusal || tcp_stat(fd, &st) < 0 || poll(&p, 1, 0) < 0)
		return false;
	if (st.listening) {
		if (p.revents)
			w->refusal = "queued_connection";
		/* The main listener is already held and polled. */
		return !w->refusal && inode != w->idle->listener_inode &&
		       add(w, fd);
	}
	if (tcp_unread(fd) > 0)
		w->refusal = "unread_data";
	else if (idle_inflight(w->idle, inode, &st))
		w->refusal = "in_flight";
	if (w->refusal)
		return false;
	/*
	 * Already closed or broken and the app has not reacted: it would
	 * wake us at once, every time. Nothing further can arrive on it.
	 */
	if (p.revents & (POLLHUP | POLLRDHUP | POLLERR))
		return false;
	if (p.revents) {	/* data landed just after the unread check */
		w->refusal = "unread_data";
		return false;
	}
	return add(w, fd);
}

const char *watch_open(struct watch *w, const struct idle *idle,
		       const struct cgroup *cg)
{
	int n;

	w->idle = idle;
	w->refusal = NULL;
	w->n = 0;
	w->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (w->epfd < 0)
		return "watch_failed";
	n = cg_pids(cg, &w->pids, &w->pids_cap);
	if (n < 0 || sockets_visit(w->pids, n, watch_socket, w) < 0)
		w->refusal = "borrow_failed";
	if (w->refusal)
		watch_close(w);
	return w->refusal;
}

void watch_close(struct watch *w)
{
	if (w->epfd < 0)
		return;
	/*
	 * Drop the epoll instance first: closing a borrowed fd alone leaves
	 * its registration, because the app still holds the file.
	 */
	close(w->epfd);
	w->epfd = -1;
	for (int i = 0; i < w->n; i++)
		close(w->fds[i]);
	w->n = 0;
}
