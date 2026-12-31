# zerod: scale-to-zero for one server process

An unprivileged daemon that freezes an idle server with the cgroup v2 freezer,
optionally pushes its memory to swap, and thaws it when traffic arrives.

## Verified on the dev machine (kernel 7.0, unprivileged, yama=1)

Inside `systemd-run --user --scope -p Delegate=yes`: child cgroups,
`+memory +pids`, `cgroup.freeze`, `memory.reclaim`, `pidfd_getfd` on a child,
`/proc/PID/pagemap` swap bit, `process_vm_readv` and `/proc/PID/mem` all work.
`memory.reclaim` can return EAGAIN even when it reclaimed everything asked:
judge it by `memory.current` / `memory.swap.current`, not the return value.

## Layout

    Makefile            builds build/zerod and build/memserver (-Wall -Wextra -Werror)
    src/                daemon, C11, no dependencies beyond libc and pthread
    workloads/          memserver.c, pyserver.py
    scripts/run.sh      wraps zerod in the delegated systemd scope
    scripts/manual.sh   freeze/reclaim/thaw by hand with plain cgroup files
    tests/              python3 unittest, standard library only
    bench/              python3 benchmark, raw CSV plus summary

## CLI contract (tests and bench depend on this)

    zerod run [options] -- CMD [ARGS...]
      --port N             app's TCP listen port (required)
      --idle-ms N          freeze after N ms idle; 0 = manual only (default 30000)
      --control PATH       unix stream control socket
      --health-port N      daemon-answered health endpoint on 127.0.0.1
      --reclaim            push memory out after freezing
      --prefetch MODE      none | before | during thaw (default none)
      --prefetch-threads N default 4
      --max-freeze-ms N    thaw after N ms frozen; 0 = off (default)
      --inflight-ms N      how long an unanswered request blocks freezing (60000)

`scripts/run.sh ARGS...` runs `build/zerod ARGS...` under
`systemd-run --user --scope -q -p Delegate=yes`.

Control socket: one command per connection, newline terminated, one JSON line
back. `freeze` (manual, ignores idleness; reply after frozen and, if enabled,
reclaimed), `thaw` (reply after thawed), `status`:
`{"ok":true,"state":"running|frozen","app_pid":N,"cgroup":"/sys/fs/cgroup/...",
"mem_current":B,"swap_current":B,"wakes":N,"freezes":N}`.

Events: one JSON object per line on stderr, each with `t_ns`
(CLOCK_MONOTONIC) and `ev`: `started`, `frozen` (freeze_us), `freeze_aborted`
(reason), `reclaimed` (before, after, swap, us), `wake` (reason: listener |
conn | control | max_freeze | signal), `thawed` (thaw_us), `prefetched`
(pages, us), `app_exit` (status).

Health port: answers every HTTP request itself, 200 with the status JSON,
503 once the app has exited. It never thaws the app.

## Daemon behaviour

- The daemon moves itself to a `supervisor` child cgroup; the app is forked into
  a `workload` child, placed there before exec (pipe barrier).
- Single thread owns the state machine. Only prefetch uses worker threads.
- Freeze: write 1, wait for `frozen 1` in `cgroup.events`, with a timeout.
- Listener: found by scanning the workload's fds for a listening TCP socket on
  `--port`, borrowed with `pidfd_getfd`, held, polled edge-triggered while
  running (new connection resets the idle timer). Never accept() on it.
  Close it when the app exits.
- Already-open connections never show on the listener. After the freeze is
  confirmed (fd tables are now stable) borrow every TCP socket of every
  workload process. If one has unread data, the listener has a queued
  connection, or a request is in flight, abort and thaw. Otherwise poll them
  all for IN, RDHUP, HUP, ERR (never OUT) and close every one before thawing.
  Events already true at freeze time (a half-closed socket the app never
  closed) are not watched, or it would wake forever.
- Idleness while running: sample every min(idle/10, 200 ms). Sockets are
  borrowed only for the duration of the sample. Activity is a change in TCP_INFO
  byte counters, a new connection, or workload CPU above 1% of one core.
  In flight, for at most `--inflight-ms`, is judged on connections accepted
  on `--port` only (on the app's own client connections "received last" means
  done): data arrived and nothing was ever sent; or data arrived more
  recently than it was sent; or unsent response bytes are still queued.
- Reclaim in bounded chunks (32 MiB), checking for wake events between chunks.
- Prefetch: after reclaim, record swapped pages from pagemap (off the wake
  path). On wake read one byte per page with `process_vm_readv`, split across
  threads; `before` joins and then thaws, `during` thaws and then reads. Also
  `posix_fadvise(WILLNEED)` the mapped regular files. `process_madvise` is not
  usable: it needs CAP_SYS_NICE.
- SIGTERM/SIGINT: thaw, forward to the app, wait, clean up cgroups.
- If the daemon is SIGKILLed the app must not stay frozen: a tiny watchdog
  child in `supervisor` holds a pipe and writes `cgroup.freeze=0` on EOF.
  It also has to cope with the daemon's own process group being signalled.
- Child exit status becomes the daemon's exit status.

## Behaviour worth knowing

- TCP_INFO timestamps have 1 ms resolution. A quick response and a client
  that sends its next request at once both read as a tie. Ties are broken by
  data segment counts (more in than out since the last sample means a request
  is waiting). This misses a response split over several segments: such a
  request, if it then sleeps on a timer with no CPU use and no socket
  traffic, can be frozen, and only new traffic or `--max-freeze-ms` wakes it.
  The reverse error (a multi-segment upload answered within 1 ms) merely
  delays freezing by up to `--inflight-ms`.
- The unread-data, queued-connection and in-flight checks apply to manual
  `freeze` too, which then answers `{"ok":false,"error":REASON}`. Reasons:
  timeout, unread_data, queued_connection, in_flight, borrow_failed,
  watch_failed. A wake during reclaim answers the pending `freeze` with
  "woken during reclaim".
- Peer FINs are not requests. A socket already half-closed or broken at
  freeze time is left unwatched.
- zerod must start as the only process in its cgroup (`scripts/run.sh`).
- The app gets its own process group; SIGTERM, SIGINT and SIGHUP are
  forwarded to it. After SIGTERM or SIGINT it has 10 s before being killed.
- zerod exits when the app's first process does, killing any stragglers, so
  the health port's 503 only reaches requests already queued at that moment.
- A listener the app closes is released at the next sample (at most 200 ms).
  Until then the port stays bound, so an app that reopens it on its own
  (not on a signal) gets EADDRINUSE unless it retries.
- On a forwarded signal the listener is released at once. After SIGHUP it is
  not borrowed again for 1 s, so idle freezing pauses that long.
- `--prefetch before` runs on the wake path: the health port and control
  socket do not answer until it finishes.

## Workloads

`memserver --port N --mem MB`: single-threaded, HTTP/1.1 keep-alive.
Allocates and fills MB of anonymous memory with non-zero, non-repeating data
(zero pages are never written to swap, which would fake the numbers).
`GET /touch?mb=K&rand=0|1` reads one word of every page in K MiB and returns the
checksum. `GET /` returns `ok`. Prints `ready` on stdout once listening.

`pyserver.py --port N`: a ThreadingHTTPServer with some heap, same two routes.

## Out of scope

UDP and unix sockets as wake sources, several listeners, SO_REUSEPORT workers,
apps with timers or background jobs (they do not run while frozen), health
checks sent to the app's own port (they wake it: the kernel cannot tell them
from real requests without a proxy, so point them at `--health-port`).
Idle detection is a heuristic: a request the app has already read and is
sleeping on cannot be seen beyond `--inflight-ms`.
