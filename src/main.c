#include "daemon.h"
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
	"  --reclaim      push memory out after freezing\n";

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
	enum { O_PORT = 1, O_IDLE, O_CONTROL, O_INFLIGHT, O_RECLAIM };
	static const struct option longopts[] = {
		{ "port", required_argument, NULL, O_PORT },
		{ "idle-ms", required_argument, NULL, O_IDLE },
		{ "control", required_argument, NULL, O_CONTROL },
		{ "inflight-ms", required_argument, NULL, O_INFLIGHT },
		{ "reclaim", no_argument, NULL, O_RECLAIM },
		{ NULL, 0, NULL, 0 },
	};
	struct options opt = {
		.idle_ms = 30000,
		.inflight_ms = 60000,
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
