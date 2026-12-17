#!/usr/bin/env bash
# Usage: stop-cache.sh <CLI port> <host PID of the cache container's first process>
# Runs in the load container (--pid host) at the end of a run: stops the
# child on the CLI, timed, then sends SIGTERM to cache-entry.sh, which passes
# it to the manager, and times that until the process has gone. Prints one
# line of key=value pairs; vinyladm's own output goes to stderr.
set -uo pipefail
port=${1:?CLI port} pid=${2:?first PID}
export LD_LIBRARY_PATH=/opt/vinyl/lib
t0=$(date +%s.%N)
/opt/vinyl/bin/vinyladm -t 300 -T "127.0.0.1:$port" -S /vsm/secret stop >&2
rc=$?
t1=$(date +%s.%N)
/opt/vinyl/bin/vinyladm -T "127.0.0.1:$port" -S /vsm/secret status >&2
kill -TERM "$pid" 2>/dev/null
for _ in $(seq 12000); do [[ -e /proc/$pid ]] || break; sleep 0.01; done
t2=$(date +%s.%N)
gone=yes; [[ -e /proc/$pid ]] && gone=no
awk -v rc="$rc" -v a="$t0" -v b="$t1" -v c="$t2" -v g="$gone" \
    'BEGIN {printf "stop_command_exit=%s child_stop_seconds=%.3f manager_stop_seconds=%.3f manager_gone=%s\n", rc, b-a, c-b, g}'
