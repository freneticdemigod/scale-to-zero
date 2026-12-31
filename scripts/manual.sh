#!/usr/bin/env bash
# Phase 1: freeze, reclaim and thaw a server by hand with plain cgroup v2
# files. No zerod involved.
#
#   scripts/manual.sh                       memserver with 256 MiB
#   APP=pyserver MEM=64 scripts/manual.sh
#
# Unprivileged: runs itself inside a delegated systemd user scope.
set -euo pipefail

if [[ ${1:-} != --inside ]]; then
    exec systemd-run --user --scope -q -p Delegate=yes -- \
        bash "$(readlink -f "$0")" --inside
fi

root=$(dirname "$(dirname "$(readlink -f "$0")")")
app=${APP:-memserver}
mem=${MEM:-256}
port=${PORT:-$(/usr/bin/python3 -c 'import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])')}

scope=/sys/fs/cgroup$(sed -n 's/^0:://p' /proc/self/cgroup)
sup=$scope/supervisor
wl=$scope/workload
tmp=$(mktemp -d)
pid=

cleanup() {
    set +e
    if [[ -d $wl ]]; then
        echo 0 >"$wl/cgroup.freeze"
    fi
    if [[ -n $pid ]]; then
        kill "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
    fi
    rm -rf "$tmp"
    # A cgroup with controllers enabled cannot hold processes, so disable
    # them before moving back out of supervisor.
    echo "-memory -pids" >"$scope/cgroup.subtree_control"
    echo $$ >"$scope/cgroup.procs"
    rmdir "$wl" "$sup"
}
trap cleanup EXIT

# Same rule the other way round: leave the scope before enabling controllers.
mkdir "$sup" "$wl"
echo $$ >"$sup/cgroup.procs"
echo "+memory +pids" >"$scope/cgroup.subtree_control"

case $app in
memserver)
    bin=$root/build/memserver
    if [[ ! -x $bin ]]; then
        bin=$tmp/memserver
        gcc -std=c11 -O2 -Wall -Wextra -Werror \
            "$root/workloads/memserver.c" -o "$bin"
    fi
    cmd=("$bin")
    ;;
pyserver)
    cmd=(/usr/bin/python3 "$root/workloads/pyserver.py")
    ;;
*)
    echo "APP must be memserver or pyserver" >&2
    exit 2
    ;;
esac

# Join the cgroup before exec so every page is charged to it.
sh -c 'echo $$ >"$0" && exec "$@"' "$wl/cgroup.procs" \
    "${cmd[@]}" --port "$port" --mem "$mem" >"$tmp/out" &
pid=$!

for _ in $(seq 600); do
    grep -qx ready "$tmp/out" && break
    kill -0 "$pid" 2>/dev/null || { echo "server exited" >&2; exit 1; }
    sleep 0.1
done
grep -qx ready "$tmp/out" || { echo "server not ready" >&2; exit 1; }

url=http://127.0.0.1:$port

now_us() {
    now=${EPOCHREALTIME/[.,]/}
}

# Sets $ms to the time since $1 without forking, which would cost about as
# much as the operations being timed.
ms_since() {
    now_us
    printf -v ms '%d.%03d' $(((now - $1) / 1000)) $(((now - $1) % 1000))
}

show_mem() {
    local cur swap
    cur=$(<"$wl/memory.current")
    swap=$(<"$wl/memory.swap.current")
    printf '  %-16s memory.current %4d MiB   memory.swap.current %4d MiB\n' \
        "$1" $((cur >> 20)) $((swap >> 20))
}

# Spins on builtins only: the transition takes well under a sleep's overhead.
wait_frozen() {
    local key value end=$((SECONDS + 10))
    while ((SECONDS < end)); do
        while read -r key value; do
            [[ $key == frozen && $value == "$1" ]] && return 0
        done <"$wl/cgroup.events"
    done
    echo "cgroup did not reach frozen $1" >&2
    return 1
}

freeze() {
    now_us
    local t0=$now
    echo 1 >"$wl/cgroup.freeze"
    wait_frozen 1
    ms_since "$t0"
    echo "  frozen in $ms ms"
}

thaw() {
    now_us
    local t0=$now
    echo 0 >"$wl/cgroup.freeze"
    wait_frozen 0
    ms_since "$t0"
    echo "  thawed in $ms ms"
}

reclaim() {
    local t0 want
    want=$(<"$wl/memory.current")
    now_us
    t0=$now
    # EAGAIN can come back even when everything was reclaimed.
    if ! { echo "$want" >"$wl/memory.reclaim"; } 2>/dev/null; then
        echo "  memory.reclaim returned an error; see the numbers below"
    fi
    ms_since "$t0"
    echo "  reclaim took $ms ms"
}

request() {
    local seconds
    seconds=$(curl -sS --fail --max-time 60 -o /dev/null \
        -w '%{time_total}' "$url$1")
    awk -v s="$seconds" -v p="$1" \
        'BEGIN { printf "  GET %-24s %9.3f ms\n", p, s * 1000 }'
}

echo "$app, $mem MiB, port $port, kernel $(uname -r)"
echo "cgroup $wl"

echo
echo "== warm, never frozen"
request /
request "/touch?mb=$mem"
request "/touch?mb=$mem&rand=1"

echo
echo "== freeze only"
show_mem "before freeze"
freeze
if curl -s --max-time 1 -o /dev/null "$url/"; then
    echo "  unexpected: a frozen server answered" >&2
    exit 1
fi
echo "  GET / while frozen: no answer within 1 s"
thaw
show_mem "after thaw"
echo "  first request after thaw:"
request /

# Each case starts from a fully reclaimed server, so the first request pays
# the whole page-in cost of what it touches.
for path in / "/touch?mb=$mem" "/touch?mb=$mem&rand=1"; do
    echo
    echo "== freeze, reclaim, thaw, then GET $path"
    show_mem "before freeze"
    freeze
    reclaim
    show_mem "after reclaim"
    thaw
    show_mem "after thaw"
    echo "  first request after thaw, then the same again:"
    request "$path"
    request "$path"
    show_mem "after requests"
done
