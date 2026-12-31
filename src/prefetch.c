#include "prefetch.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define PM_SWAPPED (1ull << 62)
#define BATCH 64

void prefetch_init(struct prefetch *p)
{
	p->done_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (p->done_fd < 0)
		die("eventfd: %s", strerror(errno));
}

void prefetch_forget(struct prefetch *p)
{
	for (int i = 0; i < p->nfiles; i++)
		close(p->files[i].fd);
	p->nfiles = 0;
	p->npages = 0;
}

static void add_page(struct prefetch *p, pid_t pid, uint64_t addr)
{
	if (p->npages == p->cap_pages) {
		p->cap_pages = p->cap_pages ? p->cap_pages * 2 : 4096;
		p->pages = xrealloc(p->pages,
				    p->cap_pages * sizeof(*p->pages));
	}
	p->pages[p->npages++] = (struct page){ .addr = addr, .pid = pid };
}

/* Opened now so that the wake path does no path lookups. */
static void add_file(struct prefetch *p, const char *path, uint64_t ino,
		     uint64_t off, uint64_t len)
{
	struct stat st;
	int fd;

	for (int i = 0; i < p->nfiles; i++)
		if (p->files[i].ino == ino && p->files[i].off == off)
			return;
	/* Check before opening: opening a device can have effects. */
	if (stat(path, &st) < 0 || !S_ISREG(st.st_mode))
		return;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
	if (fd < 0)	/* deleted or unreadable: only a lost hint */
		return;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_ino != ino) {
		close(fd);
		return;
	}
	if (p->nfiles == p->cap_files) {
		p->cap_files = p->cap_files ? p->cap_files * 2 : 64;
		p->files = xrealloc(p->files, (size_t)p->cap_files *
						      sizeof(*p->files));
	}
	p->files[p->nfiles++] = (struct region){
		.fd = fd, .ino = ino, .off = off, .len = len,
	};
}

static void scan_range(struct prefetch *p, pid_t pid, int pagemap,
		       uint64_t start, uint64_t end)
{
	uint64_t size = (uint64_t)sysconf(_SC_PAGESIZE);
	uint64_t entry[1024];

	for (uint64_t a = start; a < end;) {
		uint64_t want = (end - a) / size;
		ssize_t n;

		if (want > 1024)
			want = 1024;
		n = pread(pagemap, entry, want * 8, (off_t)(a / size * 8));
		if (n < 8)
			return;
		for (ssize_t i = 0; i < n / 8; i++, a += size)
			if (entry[i] & PM_SWAPPED)
				add_page(p, pid, a);
	}
}

static void scan_process(struct prefetch *p, pid_t pid)
{
	char path[64], line[4352];
	FILE *maps;
	int pagemap;

	snprintf(path, sizeof(path), "/proc/%d/pagemap", (int)pid);
	pagemap = open(path, O_RDONLY | O_CLOEXEC);
	snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
	maps = fopen(path, "re");
	while (pagemap >= 0 && maps && fgets(line, sizeof(line), maps)) {
		uint64_t start, end, off, ino;
		char perms[5];
		int name = 0;

		line[strcspn(line, "\n")] = '\0';
		if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s %" SCNx64
			   " %*s %" SCNu64 " %n", &start, &end, perms, &off,
			   &ino, &name) != 5)
			continue;
		/* Skips the huge PROT_NONE reservations some runtimes make. */
		if (strncmp(perms, "---", 3) == 0)
			continue;
		scan_range(p, pid, pagemap, start, end);
		if (ino && line[name] == '/')
			add_file(p, line + name, ino, off, end - start);
	}
	if (maps)
		fclose(maps);
	if (pagemap >= 0)
		close(pagemap);
}

void prefetch_record(struct prefetch *p, const struct cgroup *cg)
{
	int n = cg_pids(cg, &p->pids, &p->pids_cap);

	prefetch_forget(p);
	for (int i = 0; i < n; i++)
		scan_process(p, p->pids[i]);
}

/* Reading one byte through the other address space faults the page in. */
static void load(struct prefetch *p, size_t from, size_t to)
{
	while (from < to) {
		struct iovec remote[BATCH];
		char sink[BATCH];
		struct iovec local = { .iov_base = sink };
		pid_t pid = p->pages[from].pid;
		size_t n = 0;
		ssize_t got;

		while (from + n < to && n < BATCH &&
		       p->pages[from + n].pid == pid) {
			remote[n].iov_base =
				(void *)(uintptr_t)p->pages[from + n].addr;
			remote[n].iov_len = 1;
			n++;
		}
		local.iov_len = n;
		got = process_vm_readv(pid, &local, 1, remote, n, 0);
		if (got < 0 && errno != EFAULT)
			return;		/* the process is gone */
		if (got < 0)
			got = 0;
		atomic_fetch_add(&p->loaded, (size_t)got);
		/* Short read: step over the page unmapped since recording. */
		from += (size_t)got < n ? (size_t)got + 1 : n;
	}
}

static void *worker(void *arg)
{
	struct prefetch *p = arg;
	uint64_t one = 1;

	/* One thread issues the readahead hints for file mappings. */
	if (atomic_fetch_add(&p->claimed, 1) == 0)
		for (int i = 0; i < p->nfiles; i++)
			posix_fadvise(p->files[i].fd, (off_t)p->files[i].off,
				      (off_t)p->files[i].len,
				      POSIX_FADV_WILLNEED);
	while (!atomic_load(&p->cancel)) {
		size_t from = atomic_fetch_add(&p->next, BATCH);

		if (from >= p->npages)
			break;
		load(p, from, from + BATCH < p->npages ? from + BATCH :
							 p->npages);
	}
	if (atomic_fetch_sub(&p->running, 1) == 1) {
		p->end = now_ns();
		if (write(p->done_fd, &one, sizeof(one)) < 0)
			warn("eventfd: %s", strerror(errno));
	}
	return NULL;
}

void prefetch_start(struct prefetch *p, int threads)
{
	atomic_store(&p->next, 0);
	atomic_store(&p->loaded, 0);
	atomic_store(&p->claimed, 0);
	atomic_store(&p->cancel, false);
	/* Counted up front so an early finisher cannot signal completion. */
	atomic_store(&p->running, threads);
	p->start = p->end = now_ns();
	while (p->nthreads < threads) {
		int err = pthread_create(&p->threads[p->nthreads], NULL,
					 worker, p);

		if (err) {
			warn("pthread_create: %s", strerror(err));
			atomic_fetch_sub(&p->running, threads - p->nthreads);
			break;
		}
		p->nthreads++;
	}
}

void prefetch_finish(struct prefetch *p)
{
	uint64_t count;

	if (!p->nthreads)
		return;
	for (int i = 0; i < p->nthreads; i++)
		pthread_join(p->threads[i], NULL);
	p->nthreads = 0;
	/* Clear the signal; it may already have been consumed. */
	if (read(p->done_fd, &count, sizeof(count)) < 0 && errno != EAGAIN)
		warn("eventfd: %s", strerror(errno));
	event("prefetched", ",\"pages\":%zu,\"us\":%" PRIu64,
	      atomic_load(&p->loaded), (p->end - p->start) / US_NS);
}
