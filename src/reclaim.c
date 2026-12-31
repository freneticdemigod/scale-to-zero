#include "reclaim.h"
#include "util.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define CHUNK ((uint64_t)32 << 20)
#define PROGRESS ((uint64_t)1 << 20)
#define MAX_STALLS 3

void reclaim_start(struct reclaim *r, const struct cgroup *cg)
{
	r->active = true;
	r->start = now_ns();
	r->before = cg_value(cg, "memory.current");
	r->asked = 0;
	r->stalls = 0;
}

bool reclaim_step(struct reclaim *r, const struct cgroup *cg)
{
	char path[CG_PATH + 64], amount[32];
	uint64_t cur = cg_value(cg, "memory.current");
	uint64_t chunk = cur < CHUNK ? cur : CHUNK;
	uint64_t after;
	bool failed = false;

	snprintf(path, sizeof(path), "%s/memory.reclaim", cg->work);
	snprintf(amount, sizeof(amount), "%" PRIu64, chunk);
	/* EAGAIN means "less than asked", which the numbers below show. */
	if (chunk && write_str(path, amount) < 0 && errno != EAGAIN) {
		warn("memory.reclaim: %s", strerror(errno));
		failed = true;
	}
	r->asked += chunk;
	after = cg_value(cg, "memory.current");
	r->stalls = after + PROGRESS > cur ? r->stalls + 1 : 0;
	/* The asked bound stops us if something keeps charging the group. */
	if (!failed && chunk && r->stalls < MAX_STALLS &&
	    r->asked < 2 * r->before + CHUNK)
		return false;
	r->active = false;
	event("reclaimed", ",\"before\":%" PRIu64 ",\"after\":%" PRIu64
	      ",\"swap\":%" PRIu64 ",\"us\":%" PRIu64, r->before, after,
	      cg_value(cg, "memory.swap.current"),
	      (now_ns() - r->start) / US_NS);
	return true;
}
