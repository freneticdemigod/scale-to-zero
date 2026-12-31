#include "watchdog.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void run(int pipe_fd, int freeze_fd)
{
	int null = open("/dev/null", O_RDWR);
	char byte;

	/* Out of reach of signals sent to the daemon's process group. */
	setsid();
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	signal(SIGQUIT, SIG_IGN);
	/* Holding our output open would delay whoever reads it to EOF. */
	if (null >= 0) {
		dup2(null, STDIN_FILENO);
		dup2(null, STDOUT_FILENO);
		dup2(null, STDERR_FILENO);
		close(null);
	}
	/* Nothing is ever written: read returns when the daemon is gone. */
	while (read(pipe_fd, &byte, 1) < 0 && errno == EINTR)
		;
	/* Fails harmlessly if the daemon already removed the cgroup. */
	if (write(freeze_fd, "0", 1) < 0)
		_exit(1);
	_exit(0);
}

void watchdog_start(struct watchdog *w, const struct cgroup *cg)
{
	char path[CG_PATH + 64];
	int fds[2], freeze_fd;

	snprintf(path, sizeof(path), "%s/cgroup.freeze", cg->work);
	freeze_fd = open(path, O_WRONLY | O_CLOEXEC);
	if (freeze_fd < 0 || pipe2(fds, O_CLOEXEC) < 0)
		die("watchdog: %s", strerror(errno));
	w->pid = fork();
	if (w->pid < 0)
		die("watchdog fork: %s", strerror(errno));
	if (w->pid == 0) {
		close(fds[1]);
		run(fds[0], freeze_fd);
	}
	close(fds[0]);
	close(freeze_fd);
	w->pipe_fd = fds[1];
}

void watchdog_stop(struct watchdog *w)
{
	close(w->pipe_fd);
	/* ECHILD: it was already reaped with the others. */
	if (waitpid(w->pid, NULL, 0) < 0 && errno != ECHILD)
		warn("wait for watchdog: %s", strerror(errno));
}
