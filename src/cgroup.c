#include "cgroup.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void cg_path(char *out, size_t cap, const char *dir, const char *file)
{
	if ((size_t)snprintf(out, cap, "%s/%s", dir, file) >= cap)
		die("cgroup path too long: %s/%s", dir, file);
}

static int cg_write(const char *dir, const char *file, const char *s)
{
	char path[CG_PATH + 64];

	cg_path(path, sizeof(path), dir, file);
	return write_str(path, s);
}

static int cg_read(const char *dir, const char *file, char *buf, size_t cap)
{
	char path[CG_PATH + 64];

	cg_path(path, sizeof(path), dir, file);
	return read_str(path, buf, cap);
}

static void find_own(char *out, size_t cap)
{
	char buf[CG_PATH];
	char *p;

	if (read_str("/proc/self/cgroup", buf, sizeof(buf)) < 0)
		die("/proc/self/cgroup: %s", strerror(errno));
	p = strstr(buf, "0::");
	if (!p)
		die("cgroup v2 is required");
	p += 3;
	p[strcspn(p, "\n")] = '\0';
	if ((size_t)snprintf(out, cap, "/sys/fs/cgroup%s", p) >= cap)
		die("cgroup path too long");
}

void cg_setup(struct cgroup *cg)
{
	char procs[256], self[32];

	find_own(cg->root, sizeof(cg->root));
	snprintf(self, sizeof(self), "%d\n", (int)getpid());
	/*
	 * Refuse a shared cgroup (a terminal's, say) before touching it: we
	 * may only subdivide one that holds nothing but us.
	 */
	if (cg_read(cg->root, "cgroup.procs", procs, sizeof(procs)) < 0 ||
	    strcmp(procs, self) != 0)
		die("%s is not ours alone; start via scripts/run.sh", cg->root);

	cg_path(cg->sup, sizeof(cg->sup), cg->root, "supervisor");
	cg_path(cg->work, sizeof(cg->work), cg->root, "workload");
	if (mkdir(cg->sup, 0755) < 0 || mkdir(cg->work, 0755) < 0)
		die("mkdir in %s: %s", cg->root, strerror(errno));
	if (cg_write(cg->sup, "cgroup.procs", "0") < 0)
		die("join supervisor cgroup: %s", strerror(errno));
	if (cg_write(cg->root, "cgroup.subtree_control", "+memory +pids") < 0)
		die("enable memory controller: %s", strerror(errno));
}

/* rmdir fails with EBUSY for a moment after the last process is reaped. */
static void remove_dir(const char *dir)
{
	for (int i = 0; i < 100; i++) {
		if (rmdir(dir) == 0 || errno != EBUSY)
			return;
		usleep(5000);
	}
	warn("could not remove %s: %s", dir, strerror(errno));
}

void cg_teardown(struct cgroup *cg)
{
	remove_dir(cg->work);
	/* A cgroup with controllers enabled cannot hold processes. */
	if (cg_write(cg->root, "cgroup.subtree_control", "-memory -pids") < 0 ||
	    cg_write(cg->root, "cgroup.procs", "0") < 0) {
		warn("leave supervisor cgroup: %s", strerror(errno));
		return;
	}
	remove_dir(cg->sup);
}

int cg_add(const struct cgroup *cg, pid_t pid)
{
	char s[32];

	snprintf(s, sizeof(s), "%d", (int)pid);
	return cg_write(cg->work, "cgroup.procs", s);
}

/* Wait for "key value" to show up in cgroup.events. */
static int wait_event(const struct cgroup *cg, const char *want, int timeout_ms)
{
	uint64_t end = now_ns() + (uint64_t)timeout_ms * MS_NS;
	char path[CG_PATH + 64], buf[256];
	int ret = -1;
	int fd;

	cg_path(path, sizeof(path), cg->work, "cgroup.events");
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLPRI };
		ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
		uint64_t now = now_ns();

		if (n < 0)
			break;
		buf[n] = '\0';
		if (strstr(buf, want)) {
			ret = 0;
			break;
		}
		if (now >= end) {
			errno = ETIMEDOUT;
			break;
		}
		if (poll(&p, 1, (int)((end - now) / MS_NS) + 1) < 0 &&
		    errno != EINTR)
			break;
	}
	close(fd);
	return ret;
}

int cg_freeze(const struct cgroup *cg, bool frozen, int timeout_ms)
{
	if (cg_write(cg->work, "cgroup.freeze", frozen ? "1" : "0") < 0)
		return -1;
	return wait_event(cg, frozen ? "frozen 1" : "frozen 0", timeout_ms);
}

void cg_kill(const struct cgroup *cg)
{
	if (cg_write(cg->work, "cgroup.kill", "1") < 0)
		warn("cgroup.kill: %s", strerror(errno));
	else if (wait_event(cg, "populated 0", 5000) < 0)
		warn("workload still populated after kill");
}

int cg_pids(const struct cgroup *cg, pid_t **pids, int *cap)
{
	char path[CG_PATH + 64];
	FILE *f;
	int n = 0;
	int pid;

	cg_path(path, sizeof(path), cg->work, "cgroup.procs");
	f = fopen(path, "re");
	if (!f)
		return -1;
	while (fscanf(f, "%d", &pid) == 1) {
		if (n == *cap) {
			*cap = *cap ? *cap * 2 : 16;
			*pids = xrealloc(*pids, (size_t)*cap * sizeof(**pids));
		}
		(*pids)[n++] = pid;
	}
	fclose(f);
	return n;
}

uint64_t cg_value(const struct cgroup *cg, const char *file)
{
	char buf[64];

	if (cg_read(cg->work, file, buf, sizeof(buf)) < 0)
		return 0;
	return strtoull(buf, NULL, 10);
}
