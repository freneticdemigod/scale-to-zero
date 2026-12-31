#include "daemon.h"
#include "prefetch.h"
#include "util.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char usage[] =
	"usage: zerod run --port N [options] -- CMD [ARGS...]\n"
	"  --port N       app's TCP listen port\n"
	"  --idle-ms N    freeze after N ms idle, 0 = manual only (30000)\n"
	"  --control PATH unix control socket\n"
	"  --inflight-ms N  unanswered request blocks freezing (60000)\n"
	"  --reclaim      push memory out after freezing\n"
	"  --prefetch MODE  none, before or during the thaw (none)\n"
	"  --prefetch-threads N  (4)\n"
	"  --health-port N  health endpoint answered by zerod on 127.0.0.1\n"
	"  --max-freeze-ms N  thaw after N ms frozen, 0 = off (0)\n";

static enum prefetch_mode prefetch_mode(const char *s)
{
	if (strcmp(s, "none") == 0)
		return PREFETCH_NONE;
	if (strcmp(s, "before") == 0)
		return PREFETCH_BEFORE;
	if (strcmp(s, "during") == 0)
		return PREFETCH_DURING;
	die("bad value for --prefetch: %s", s);
}

static long number(const char *s, long min, long max, const char *name)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || end == s || *end || v < min || v > max)
		die("bad value for %s: %s", name, s);
	return v;
}

int main(int argc, char **argv)
{
	enum { O_PORT = 1, O_IDLE, O_CONTROL, O_INFLIGHT, O_RECLAIM, O_PREFETCH,
	       O_THREADS,
	       O_HEALTH, O_MAX_FREEZE };
	static const struct option longopts[] = {
		{ "port", required_argument, NULL, O_PORT },
		{ "idle-ms", required_argument, NULL, O_IDLE },
		{ "control", required_argument, NULL, O_CONTROL },
		{ "inflight-ms", required_argument, NULL, O_INFLIGHT },
		{ "reclaim", no_argument, NULL, O_RECLAIM },
		{ "prefetch", required_argument, NULL, O_PREFETCH },
		{ "prefetch-threads", required_argument, NULL, O_THREADS },
		{ "health-port", required_argument, NULL, O_HEALTH },
		{ "max-freeze-ms", required_argument, NULL, O_MAX_FREEZE },
		{ NULL, 0, NULL, 0 },
	};
	struct options opt = {
		.idle_ms = 30000,
		.inflight_ms = 60000,
		.prefetch_threads = 4,
	};
	int c;

	if (argc < 2 || strcmp(argv[1], "run") != 0) {
		fputs(usage, stderr);
		return 2;
	}
	/* '+' stops at the first non-option: the rest is the app's. */
	while ((c = getopt_long(argc - 1, argv + 1, "+", longopts,
				NULL)) != -1) {
		switch (c) {
		case O_PORT:
			opt.port = (int)number(optarg, 1, 65535, "--port");
			break;
		case O_IDLE:
			opt.idle_ms = number(optarg, 0, INT_MAX, "--idle-ms");
			break;
		case O_CONTROL:
			opt.control = optarg;
			break;
		case O_INFLIGHT:
			opt.inflight_ms = number(optarg, 0, INT_MAX,
						 "--inflight-ms");
			break;
		case O_RECLAIM:
			opt.reclaim = true;
			break;
		case O_PREFETCH:
			opt.prefetch = prefetch_mode(optarg);
			break;
		case O_THREADS:
			opt.prefetch_threads = (int)number(
				optarg, 1, PREFETCH_MAX_THREADS,
				"--prefetch-threads");
			break;
		case O_HEALTH:
			opt.health_port = (int)number(optarg, 1, 65535,
						      "--health-port");
			break;
		case O_MAX_FREEZE:
			opt.max_freeze_ms = number(optarg, 0, INT_MAX,
						   "--max-freeze-ms");
			break;
		default:
			fputs(usage, stderr);
			return 2;
		}
	}
	opt.cmd = argv + 1 + optind;
	if (!opt.port || !opt.cmd[0]) {
		fputs(usage, stderr);
		return 2;
	}
	return daemon_run(&opt);
}
