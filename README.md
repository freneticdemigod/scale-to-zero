# scale-to-zero

`zerod` freezes an idle server with the cgroup v2 freezer, optionally pushes
its memory to swap, and thaws it when traffic arrives. No root needed, and the
server is not modified.

    make
    scripts/run.sh run --port 8080 --idle-ms 5000 --reclaim \
        --prefetch during --health-port 9090 --control /tmp/zerod.sock \
        -- build/memserver --port 8080 --mem 256

Needs Linux with cgroup v2, a systemd user session that delegates `memory` and
`pids`, `pidfd_getfd`, and swap for `--reclaim` to move anonymous memory.
Developed and tested on kernel 7.0 only.

## How it works

- zerod starts the server as its child in its own cgroup.
- It borrows the listening socket with `pidfd_getfd`. It never calls
  `accept()`: while the server is frozen the kernel still queues connections,
  and a readable listener is the signal to thaw.
- Open connections never show on the listener, so after freezing zerod also
  borrows every TCP socket the server holds, watches them, and closes its
  copies before thawing (a lingering copy would swallow the server's FIN).
- Idle means no new connections, no bytes moving, CPU under 1% of a core and
  no request waiting for a reply.
- Health checks go to `--health-port`, which zerod answers itself without
  waking anything.
- `--reclaim` writes `memory.reclaim` in chunks. `--prefetch` records which
  pages went to swap and reads them back with `process_vm_readv` on wake.

Details in [docs/design.md](docs/design.md).

Control socket commands: `freeze`, `thaw`, `status`, one per connection:

    echo status | nc -U /tmp/zerod.sock

## Results

Time from `connect()` to the full reply for the first request after wake.
256 MiB server, median of 15 trials, one laptop with an NVMe swapfile.

| mode | tiny request | touches 10% (random) | touches 100% (sequential) |
|---|---|---|---|
| warm, never frozen | 0.2 ms | 0.5 ms | 0.8 ms |
| frozen | 0.3 ms | 0.5 ms | 0.9 ms |
| frozen + reclaimed | 18 ms | 529 ms | 804 ms |
| prefetch before thaw | 564 ms | 572 ms | 574 ms |
| prefetch during thaw | 2.3 ms | 82 ms | 580 ms |

- Freezing alone costs almost nothing and frees no memory.
- Reclaim took resident memory from 258 MiB to about 1 MiB.
- Prefetching during the thaw was the best reclaimed mode here.
  Prefetching before the thaw makes a small request pay for every page.
- The spread is large. Cold "tiny" ranged from 1.4 to 369 ms.
- These are "after `memory.reclaim`" numbers, not disk-cold ones: without root
  the swap cache and page cache cannot be dropped.

Ranges and raw data are in [bench/results](bench/results). Reproduce with
`bench/bench.py --mem 256 --trials 15` (over 10 minutes).

`scripts/manual.sh` does the same freeze, reclaim and thaw by hand with plain
cgroup files, without zerod. In one run of it, touching all 256 MiB in random
order after reclaim took 5.5 s against 3 ms warm, so access order matters far
more than the table above shows.

## Limits

- Idle detection is a guess. A request the server has read and is sleeping on
  is protected by the in-flight check for `--inflight-ms` (60 s). If a reply
  spans several segments and the next request follows within 1 ms, the server
  can still be frozen mid-request.
- Timers and background jobs do not run while frozen.
- Health checks sent to the server's own port wake it. The kernel cannot tell
  them from real requests; use `--health-port`.
- One TCP listener. No UDP or unix sockets as wake sources, no `SO_REUSEPORT`
  workers.
- An outbound connect still in progress at freeze time does not wake the
  server when it completes.
- A server that closes and reopens its listener without a signal can get
  `EADDRINUSE` for up to 200 ms.

## Tests

    make && /usr/bin/python3 -m unittest discover -s tests

36 end-to-end tests, about 40 s. The reclaim tests are skipped without swap.
No test covers a wake that arrives in the middle of a reclaim.
