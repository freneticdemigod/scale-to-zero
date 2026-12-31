#include "daemon.h"
#include "cgroup.h"
#include "idle.h"
#include "prefetch.h"
#include "reclaim.h"
#include "server.h"
#include "util.h"
#include "watch.h"
#include "watchdog.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

#define FREEZE_TIMEOUT_MS 2000
#define STOP_GRACE_NS (10000 * MS_NS)
#define RELOAD_GRACE_NS (1000 * MS_NS)

enum {
	TAG_SIGNAL, TAG_CONTROL, TAG_HEALTH, TAG_LISTENER, TAG_WATCH,
	TAG_PREFETCH, TAG_CLIENT,
};

struct daemon {
	const struct options *opt;
	struct cgroup cg;
	struct server srv;
	int epfd;
	int sigfd;
	int control_fd;
	int health_fd;
	struct watchdog watchdog;
	sigset_t old_mask;

	pid_t app;
	bool app_exited;
	int status;		/* exit status we will return */
	uint64_t stop_deadline;	/* 0 until asked to stop */

	struct idle idle;
	struct watch watch;
	struct reclaim reclaim;
	struct prefetch prefetch;
	uint64_t last_activity, next_sample, sample_every;

	bool frozen;
	uint64_t frozen_at;
	unsigned long wakes, freezes;
};

static void watch_fd(struct daemon *d, int fd, uint32_t events, uint32_t tag)
{
	struct epoll_event ev = { .events = events, .data.u32 = tag };

	if (epoll_ctl(d->epfd, EPOLL_CTL_ADD, fd, &ev) < 0)
		die("epoll_ctl: %s", strerror(errno));
}

static void listener_found(void *ctx, int fd)
{
	/* Edge-triggered: we never accept, so the queue may stay full. */
	watch_fd(ctx, fd, EPOLLIN | EPOLLET, TAG_LISTENER);
}

static void listener_lost(void *ctx, int fd)
{
	struct daemon *d = ctx;

	/* The app still holds the file, so close() would not remove this. */
	if (epoll_ctl(d->epfd, EPOLL_CTL_DEL, fd, NULL) < 0)
		warn("epoll_ctl del: %s", strerror(errno));
}

static bool readable(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	return poll(&p, 1, 0) > 0;
}

static void status_json(struct daemon *d, char *out, size_t cap)
{
	snprintf(out, cap,
		 "{\"ok\":true,\"state\":\"%s\",\"app_pid\":%d,"
		 "\"cgroup\":\"%s\",\"mem_current\":%" PRIu64
		 ",\"swap_current\":%" PRIu64 ",\"wakes\":%lu,"
		 "\"freezes\":%lu}\n",
		 d->frozen ? "frozen" : "running", (int)d->app, d->cg.work,
		 cg_value(&d->cg, "memory.current"),
		 cg_value(&d->cg, "memory.swap.current"), d->wakes,
		 d->freezes);
}

static void reply_error(struct daemon *d, int i, const char *why)
{
	char out[128];

	snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"%s\"}\n", why);
	server_reply(&d->srv, i, out);
}

/* Answer everyone who asked for a freeze; why is NULL on success. */
static void answer_waiters(struct daemon *d, const char *why)
{
	char out[1024];

	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (d->srv.clients[i].fd < 0 || !d->srv.clients[i].waiting)
			continue;
		if (why) {
			reply_error(d, i, why);
		} else {
			status_json(d, out, sizeof(out));
			server_reply(&d->srv, i, out);
		}
	}
}

static void abort_freeze(struct daemon *d, const char *reason)
{
	if (cg_freeze(&d->cg, false, FREEZE_TIMEOUT_MS) < 0)
		die("thaw after aborted freeze: %s", strerror(errno));
	event("freeze_aborted", ",\"reason\":\"%s\"", reason);
	d->last_activity = now_ns();	/* do not retry at once */
	answer_waiters(d, reason);
}

/* Nothing left to do to the frozen app. */
static void freeze_done(struct daemon *d)
{
	/* Recorded now, off the wake path, once reclaim has settled. */
	if (d->opt->prefetch != PREFETCH_NONE)
		prefetch_record(&d->prefetch, &d->cg);
	answer_waiters(d, NULL);
}

static void freeze(struct daemon *d)
{
	const char *refusal;
	uint64_t start, froze;

	/* A prefetch from the last wake must not fight the reclaim. */
	atomic_store(&d->prefetch.cancel, true);
	prefetch_finish(&d->prefetch);
	prefetch_forget(&d->prefetch);
	/* Fresh listener and history for the checks below. */
	idle_sample(&d->idle, &d->cg);
	/* It may just have dropped the listener; nothing could wake then. */
	if (d->idle.listener < 0) {
		d->last_activity = now_ns();
		event("freeze_aborted", ",\"reason\":\"no_listener\"");
		answer_waiters(d, "no_listener");
		return;
	}
	start = now_ns();
	if (cg_freeze(&d->cg, true, FREEZE_TIMEOUT_MS) < 0) {
		warn("freeze: %s", strerror(errno));
		abort_freeze(d, "timeout");
		return;
	}
	froze = now_ns();
	/* Anything that arrived while we were freezing is checked here. */
	refusal = watch_open(&d->watch, &d->idle, &d->cg);
	if (!refusal && d->idle.listener >= 0 && readable(d->idle.listener))
		refusal = "queued_connection";
	if (refusal) {
		watch_close(&d->watch);
		abort_freeze(d, refusal);
		return;
	}
	if (d->watch.n)
		watch_fd(d, d->watch.epfd, EPOLLIN, TAG_WATCH);
	d->frozen = true;
	d->frozen_at = froze;
	d->freezes++;
	event("frozen", ",\"freeze_us\":%" PRIu64,
	      (froze - start) / US_NS);
	/* Reclaim runs from the loop, so a wake can cut it short. */
	if (d->opt->reclaim)
		reclaim_start(&d->reclaim, &d->cg);
	else
		freeze_done(d);
}

static void wake(struct daemon *d, const char *reason)
{
	uint64_t start;

	if (!d->frozen)
		return;
	event("wake", ",\"reason\":\"%s\"", reason);
	watch_close(&d->watch);
	if (d->reclaim.active) {
		d->reclaim.active = false;
		answer_waiters(d, "woken during reclaim");
	}
	if (d->opt->prefetch == PREFETCH_BEFORE) {
		prefetch_start(&d->prefetch, d->opt->prefetch_threads);
		prefetch_finish(&d->prefetch);
	}
	start = now_ns();
	if (cg_freeze(&d->cg, false, FREEZE_TIMEOUT_MS) < 0)
		die("thaw: %s", strerror(errno));
	event("thawed", ",\"thaw_us\":%" PRIu64, (now_ns() - start) / US_NS);
	if (d->opt->prefetch == PREFETCH_DURING)
		prefetch_start(&d->prefetch, d->opt->prefetch_threads);
	d->frozen = false;
	d->wakes++;
	d->last_activity = d->next_sample = now_ns();
}

static void listener_event(struct daemon *d)
{
	if (!d->frozen)
		d->last_activity = now_ns();
	else if (d->idle.listener >= 0 && readable(d->idle.listener))
		wake(d, "listener");	/* not an edge from before */
}

/* Sample the app while it runs, and freeze it once it has been idle. */
static void tick(struct daemon *d, uint64_t now)
{
	if (d->frozen || d->stop_deadline || now < d->next_sample)
		return;
	idle_sample(&d->idle, &d->cg);
	d->next_sample = now + d->sample_every;
	if (d->idle.active)
		d->last_activity = now;
	/* Without the listener nothing could wake the app again. */
	if (!d->opt->idle_ms || d->idle.listener < 0 || d->idle.inflight)
		return;
	if (now - d->last_activity >= (uint64_t)d->opt->idle_ms * MS_NS)
		freeze(d);
}

static void command(struct daemon *d, int i)
{
	struct client *c = &d->srv.clients[i];
	char out[1024];

	c->buf[strcspn(c->buf, "\r\n")] = '\0';
	if (strcmp(c->buf, "status") == 0) {
		status_json(d, out, sizeof(out));
		server_reply(&d->srv, i, out);
	} else if (strcmp(c->buf, "freeze") == 0) {
		if (d->stop_deadline) {
			reply_error(d, i, "stopping");
			return;
		}
		server_wait(&d->srv, i);
		if (!d->frozen)
			freeze(d);
		else if (!d->reclaim.active)
			answer_waiters(d, NULL);
	} else if (strcmp(c->buf, "thaw") == 0) {
		wake(d, "control");
		status_json(d, out, sizeof(out));
		server_reply(&d->srv, i, out);
	} else {
		reply_error(d, i, "unknown command");
	}
}

/* Answered by us alone, so that a health check never wakes the app. */
static void health(struct daemon *d, int i)
{
	struct client *c = &d->srv.clients[i];
	bool head = strncmp(c->buf, "HEAD ", 5) == 0;
	char body[1024], out[1280];

	status_json(d, body, sizeof(body));
	snprintf(out, sizeof(out),
		 "HTTP/1.1 %s\r\nContent-Type: application/json\r\n"
		 "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
		 d->app_exited ? "503 Service Unavailable" : "200 OK",
		 strlen(body), head ? "" : body);
	server_reply(&d->srv, i, out);
}

static void client_event(struct daemon *d, int i)
{
	if (!server_read(&d->srv, i))
		return;
	if (d->srv.clients[i].kind == CLIENT_HEALTH)
		health(d, i);
	else
		command(d, i);
}

/* Whoever is already waiting on the health port learns that we are done. */
static void health_goodbye(struct daemon *d)
{
	if (d->health_fd < 0)
		return;
	server_accept(&d->srv, d->health_fd, CLIENT_HEALTH);
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (d->srv.clients[i].kind == CLIENT_HEALTH)
			client_event(d, i);
}

/* Also collects orphans, which reparent to us as subreaper. */
static void reap(struct daemon *d)
{
	int st;
	pid_t pid;

	while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
		if (pid == d->watchdog.pid)
			warn("watchdog died: a SIGKILL would now leave the "
			     "app frozen");
		if (pid != d->app)
			continue;
		d->app_exited = true;
		d->status = WIFEXITED(st) ? WEXITSTATUS(st) :
					    128 + WTERMSIG(st);
		event("app_exit", ",\"status\":%d", d->status);
	}
}

static void signals(struct daemon *d)
{
	struct signalfd_siginfo si;

	while (read(d->sigfd, &si, sizeof(si)) == sizeof(si)) {
		int sig = (int)si.ssi_signo;

		if (sig == SIGCHLD) {
			reap(d);
			continue;
		}
		wake(d, "signal");
		if (d->app_exited)
			continue;
		/* SIGHUP may only mean "reload": no deadline for that. */
		if (sig != SIGHUP && !d->stop_deadline)
			d->stop_deadline = now_ns() + STOP_GRACE_NS;
		/*
		 * A reload or shutdown closes the listener and may bind the
		 * port again at once, which our reference would prevent.
		 */
		idle_drop_listener(&d->idle);
		d->next_sample = now_ns() + RELOAD_GRACE_NS;
		/* The app leads its own group, so workers get it too. */
		if (kill(-d->app, sig) < 0)
			kill(d->app, sig);
	}
}

static void setup_signals(struct daemon *d)
{
	sigset_t mask;

	sigemptyset(&mask);
	sigaddset(&mask, SIGCHLD);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &mask, &d->old_mask) < 0)
		die("sigprocmask: %s", strerror(errno));
	/* A shell may have started us with SIGINT ignored. */
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	signal(SIGPIPE, SIG_IGN);
	d->sigfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
	if (d->sigfd < 0)
		die("signalfd: %s", strerror(errno));
}

/*
 * The child waits on a pipe until it has been moved into the workload cgroup,
 * so that all its memory is charged there and it can never escape a freeze.
 * A second close-on-exec pipe tells us whether exec worked.
 */
static void start_app(struct daemon *d)
{
	int go[2], failed[2];
	int err = 0;
	char byte = 0;

	if (pipe2(go, O_CLOEXEC) < 0 || pipe2(failed, O_CLOEXEC) < 0)
		die("pipe: %s", strerror(errno));
	d->app = fork();
	if (d->app < 0)
		die("fork: %s", strerror(errno));
	if (d->app == 0) {
		close(go[1]);
		setpgid(0, 0);
		signal(SIGPIPE, SIG_DFL);
		sigprocmask(SIG_SETMASK, &d->old_mask, NULL);
		if (read(go[0], &byte, 1) != 1)
			_exit(127);
		execvp(d->opt->cmd[0], d->opt->cmd);
		err = errno;
		if (write(failed[1], &err, sizeof(err)) < 0)
			_exit(126);
		_exit(127);
	}
	close(go[0]);
	close(failed[1]);
	setpgid(d->app, d->app);
	if (cg_add(&d->cg, d->app) < 0) {
		warn("move app into cgroup: %s", strerror(errno));
		kill(d->app, SIGKILL);
	} else if (write(go[1], &byte, 1) != 1) {
		warn("release app: %s", strerror(errno));
	}
	close(go[1]);
	if (read(failed[0], &err, sizeof(err)) == sizeof(err))
		warn("exec %s: %s", d->opt->cmd[0], strerror(err));
	close(failed[0]);
	event("started", ",\"app_pid\":%d", (int)d->app);
}

static void loop(struct daemon *d)
{
	while (!d->app_exited) {
		struct epoll_event evs[64];
		uint64_t now = now_ns();
		uint64_t next = server_expire(&d->srv, now);
		int timeout = -1;
		int n;

		if (d->stop_deadline) {
			if (now >= d->stop_deadline)
				cg_kill(&d->cg);
			else if (d->stop_deadline < next)
				next = d->stop_deadline;
		}
		if (!d->frozen && !d->stop_deadline && d->next_sample < next)
			next = d->next_sample;
		if (d->frozen && d->opt->max_freeze_ms) {
			uint64_t end = d->frozen_at +
				       (uint64_t)d->opt->max_freeze_ms * MS_NS;

			if (now >= end) {
				wake(d, "max_freeze");
				continue;
			}
			if (end < next)
				next = end;
		}
		if (d->reclaim.active)
			timeout = 0;
		else if (next != UINT64_MAX)
			timeout = next > now ?
				  (int)((next - now) / MS_NS) + 1 : 0;

		n = epoll_wait(d->epfd, evs, 64, timeout);
		if (n < 0 && errno != EINTR)
			die("epoll_wait: %s", strerror(errno));
		for (int i = 0; i < n; i++) {
			uint32_t tag = evs[i].data.u32;

			if (tag == TAG_SIGNAL)
				signals(d);
			else if (tag == TAG_LISTENER)
				listener_event(d);
			else if (tag == TAG_WATCH)
				wake(d, "conn");
			else if (tag == TAG_PREFETCH)
				prefetch_finish(&d->prefetch);
			else if (tag == TAG_CONTROL)
				server_accept(&d->srv, d->control_fd,
					      CLIENT_CONTROL);
			else if (tag == TAG_HEALTH)
				server_accept(&d->srv, d->health_fd,
					      CLIENT_HEALTH);
			else
				client_event(d, (int)(tag - TAG_CLIENT));
		}
		if (d->app_exited)
			break;
		tick(d, now_ns());
		/* One chunk per pass, after any pending wake was handled. */
		if (d->reclaim.active && reclaim_step(&d->reclaim, &d->cg))
			freeze_done(d);
	}
}

int daemon_run(const struct options *opt)
{
	static struct daemon d;
	struct rlimit nofile;

	d.opt = opt;
	d.control_fd = -1;
	d.health_fd = -1;
	d.watch.epfd = -1;
	setup_signals(&d);
	/* Orphaned grandchildren stay our descendants, hence ptraceable. */
	if (prctl(PR_SET_CHILD_SUBREAPER, 1) < 0)
		die("PR_SET_CHILD_SUBREAPER: %s", strerror(errno));
	cg_setup(&d.cg);
	/* Forked first, so that it inherits none of our sockets. */
	watchdog_start(&d.watchdog, &d.cg);
	d.epfd = epoll_create1(EPOLL_CLOEXEC);
	if (d.epfd < 0)
		die("epoll_create1: %s", strerror(errno));
	watch_fd(&d, d.sigfd, EPOLLIN, TAG_SIGNAL);
	prefetch_init(&d.prefetch);
	watch_fd(&d, d.prefetch.done_fd, EPOLLIN, TAG_PREFETCH);
	server_init(&d.srv, d.epfd, TAG_CLIENT);
	if (opt->control) {
		d.control_fd = listen_unix(opt->control);
		watch_fd(&d, d.control_fd, EPOLLIN, TAG_CONTROL);
	}
	d.idle = (struct idle){
		.port = opt->port,
		.inflight_ms = opt->inflight_ms,
		.listener = -1,
		.on_listener = listener_found,
		.on_drop = listener_lost,
		.ctx = &d,
	};
	/* min(idle / 10, 200 ms), and never a busy loop */
	d.sample_every = 200 * MS_NS;
	if (opt->idle_ms && opt->idle_ms < 2000)
		d.sample_every = (uint64_t)opt->idle_ms * MS_NS / 10;
	if (d.sample_every < MS_NS)
		d.sample_every = MS_NS;
	if (opt->health_port) {
		d.health_fd = listen_local_tcp(opt->health_port);
		watch_fd(&d, d.health_fd, EPOLLIN, TAG_HEALTH);
	}
	start_app(&d);
	/*
	 * We may hold all of the app's sockets at once. The app keeps its own
	 * limit: it has already forked.
	 */
	if (getrlimit(RLIMIT_NOFILE, &nofile) == 0) {
		nofile.rlim_cur = nofile.rlim_max;
		if (setrlimit(RLIMIT_NOFILE, &nofile) < 0)
			warn("raise fd limit: %s", strerror(errno));
	}
	d.last_activity = d.next_sample = now_ns();
	loop(&d);
	atomic_store(&d.prefetch.cancel, true);
	prefetch_finish(&d.prefetch);
	idle_drop_listener(&d.idle);

	answer_waiters(&d, "app exited");
	health_goodbye(&d);
	cg_kill(&d.cg);	/* stragglers the app left behind */
	while (waitpid(-1, NULL, WNOHANG) > 0)
		;
	watchdog_stop(&d.watchdog);
	cg_teardown(&d.cg);
	if (opt->control)
		unlink(opt->control);
	return d.status;
}
