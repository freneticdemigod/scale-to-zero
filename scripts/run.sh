#!/bin/sh
# zerod needs a cgroup of its own that it may subdivide; ask systemd for one.
dir=$(dirname "$(readlink -f "$0")")/..
exec systemd-run --user --scope -q -p Delegate=yes -- "$dir/build/zerod" "$@"
