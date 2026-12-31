#ifndef ZEROD_PREFETCH_H
#define ZEROD_PREFETCH_H

#include "cgroup.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define PREFETCH_MAX_THREADS 256

struct page {
	uint64_t addr;
	pid_t pid;
};

struct region {
	int fd;
	uint64_t ino, off, len;
};

struct prefetch {
	/* What was swapped out, recorded while frozen. */
	struct page *pages;
	size_t npages, cap_pages;
	struct region *files;
	int nfiles, cap_files;
	pid_t *pids;
	int pids_cap;

	int done_fd;		/* eventfd, readable once the last ends */
	pthread_t threads[PREFETCH_MAX_THREADS];
	int nthreads;		/* 0 while idle */
	atomic_size_t next, loaded;
	atomic_int running, claimed;
	atomic_bool cancel;
	uint64_t start, end;
};

void prefetch_init(struct prefetch *p);
void prefetch_forget(struct prefetch *p);
void prefetch_record(struct prefetch *p, const struct cgroup *cg);

/* Fault the recorded pages back in on background threads. */
void prefetch_start(struct prefetch *p, int threads);

/* Join the threads and log the result. No-op when none are running. */
void prefetch_finish(struct prefetch *p);

#endif
