#include "idle.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int by_inode(const void *a, const void *b)
{
	const struct conn_stat *x = a, *y = b;

	return x->inode < y->inode ? -1 : x->inode > y->inode;
}

static const struct conn_stat *previous(const struct idle *id, uint64_t inode)
{
	struct conn_stat key = { .inode = inode };

	if (!id->nprev)
		return NULL;
	return bsearch(&key, id->prev, (size_t)id->nprev, sizeof(key),
		       by_inode);
}

/* Was the last thing on this connection a request rather than a response? */
static bool pending(const struct tcp_stat *st, const struct conn_stat *old)
{
	uint32_t in = st->segs_in, out = st->segs_out;

	if (!st->segs_in)
		return false;
	if (!st->tx)
		return true;
	if (st->rx_ago_ms != st->tx_ago_ms)
		return st->rx_ago_ms < st->tx_ago_ms;
	/*
	 * Both in the same millisecond, so the timestamps cannot order them:
	 * a quick response, or a client that sent its next request at once.
	 * More data segments in than out since the last look means the latter.
	 * A response split over several segments can still hide it.
	 */
	if (old) {
		if (in == old->segs_in && out == old->segs_out)
			return old->pending;
		in -= old->segs_in;
		out -= old->segs_out;
	}
	return in > out;
}

bool idle_inflight(const struct idle *id, uint64_t inode,
		   const struct tcp_stat *st)
{
	/*
	 * Only the serving side: on the app's own client connections (to a
	 * database, say) "received last" means the exchange has finished.
	 */
	if (st->listening || st->local_port != id->port)
		return false;
	/* A response stuck behind a slow reader is not finished either. */
	if (st->unsent && (long)st->tx_ago_ms < id->inflight_ms)
		return true;
	return (long)st->rx_ago_ms < id->inflight_ms &&
	       pending(st, previous(id, inode));
}

static bool sample_socket(int fd, uint64_t inode, void *ctx)
{
	struct idle *id = ctx;
	const struct conn_stat *old;
	struct conn_stat *c;
	struct tcp_stat st;

	if (tcp_stat(fd, &st) < 0)
		return false;
	if (st.listening) {
		if (st.local_port != id->port)
			return false;
		if (id->listener >= 0) {
			id->listener_seen |= inode == id->listener_inode;
			return false;
		}
		id->listener = fd;
		id->listener_inode = inode;
		id->listener_seen = true;
		id->active = true;
		id->on_listener(id->ctx, fd);
		return true;
	}
	if (idle_inflight(id, inode, &st))
		id->inflight = true;
	if (id->ncur == id->cap) {
		id->cap = id->cap ? id->cap * 2 : 64;
		id->cur = xrealloc(id->cur,
				   (size_t)id->cap * sizeof(*id->cur));
		id->prev = xrealloc(id->prev,
				    (size_t)id->cap * sizeof(*id->prev));
	}
	old = previous(id, inode);
	c = &id->cur[id->ncur++];
	c->inode = inode;
	c->rx = st.rx;
	c->tx = st.tx;
	c->segs_in = st.segs_in;
	c->segs_out = st.segs_out;
	c->pending = pending(&st, old);
	if (!old || old->rx != c->rx || old->tx != c->tx)
		id->active = true;
	return false;
}

void idle_drop_listener(struct idle *id)
{
	if (id->listener < 0)
		return;
	id->on_drop(id->ctx, id->listener);
	close(id->listener);
	id->listener = -1;
}

/* More than 1% of one core since the last sample. */
static bool cpu_busy(struct idle *id, const struct cgroup *cg, uint64_t now)
{
	char path[CG_PATH + 64], buf[512];
	uint64_t usec, used, wall;

	snprintf(path, sizeof(path), "%s/cpu.stat", cg->work);
	if (read_str(path, buf, sizeof(buf)) < 0 ||
	    strncmp(buf, "usage_usec ", 11) != 0)
		return false;
	usec = strtoull(buf + 11, NULL, 10);
	used = usec - id->cpu_usec;
	wall = (now - id->sampled) / US_NS;
	id->cpu_usec = usec;
	id->sampled = now;
	return used * 100 > wall;
}

void idle_sample(struct idle *id, const struct cgroup *cg)
{
	struct conn_stat *tmp;
	int n;

	id->active = cpu_busy(id, cg, now_ns());
	id->inflight = false;
	id->listener_seen = false;
	id->ncur = 0;
	n = cg_pids(cg, &id->pids, &id->pids_cap);
	if (n < 0)
		return;
	if (sockets_visit(id->pids, n, sample_socket, id) < 0) {
		/* What we cannot see might be busy. */
		if (!id->blind)
			warn("cannot borrow the app's sockets; not freezing "
			     "while that lasts");
		id->blind = true;
		id->active = true;
		return;
	}
	id->blind = false;
	/* The app closed it: our reference must not keep the port open. */
	if (!id->listener_seen)
		idle_drop_listener(id);
	if (id->ncur)
		qsort(id->cur, (size_t)id->ncur, sizeof(*id->cur), by_inode);
	tmp = id->prev;
	id->prev = id->cur;
	id->cur = tmp;
	id->nprev = id->ncur;
}
