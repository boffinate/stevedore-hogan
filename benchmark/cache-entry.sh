#!/usr/bin/env bash
# Cache container entrypoint. The container holds vinyld alone, so its cgroup
# memory and CPU are the cache's own. Its workdir is on the shared tmpfs
# volume /vsm (the load container reads the shared-memory log from there);
# storage is under /store.
#
# vinyld runs as a child of this script, its output going through stamp.py
# to the container log and, with the arrival time of each line, to
# /vsm/cache-stamped.log. Start n writes /vsm/start-<n> (wall time just
# before vinyld is started) and /vsm/exit-<n> (its exit status). SIGTERM is
# passed to vinyld. Without RESTART_LOOP=1 the script exits with vinyld.
# With RESTART_LOOP=1 it waits after an exit for run.py to create
# /vsm/restart-go, then starts a new vinyld on the same store, in the same
# cgroup; from start 2 on, HOGAN_OBJECTS_LATER, when set, replaces
# HOGAN_OBJECTS.
set -euo pipefail
: "${CONFIG:?malloc-xkey, malloc-cachetag, fellow-xkey, fellow, hogan or malloc}"
: "${THREAD_POOLS:?}" "${THREAD_POOL_MIN:?}"
: "${HTTP_PORT:?}" "${CLI_PORT:?}"
export PATH=/opt/vinyl/sbin:/opt/vinyl/bin:$PATH
export LD_LIBRARY_PATH=/opt/vinyl/lib
export HOGAN_DIR=/opt/hogan-static
mkdir -p /vsm/home /store /evidence
printf '%s\n' hogan-bench-cli > /vsm/secret
bash /opt/harness/vcl.sh > /evidence/runtime.vcl
cp /opt/build-info.txt /evidence/build-info.txt

hogan_spec() { # objects= value -> the -s argument
    local s="hogan=hogan,/store/hogan,${HOGAN_RAM:?}"
    [[ -n "${HOGAN_OPTIONS:-}" ]] && s+=",$HOGAN_OPTIONS"
    [[ -n "${HOGAN_DISK:-}" ]] && s+=",disk=$HOGAN_DISK"
    [[ -n "$1" ]] && s+=",objects=$1"
    echo "$s"
}
case "$CONFIG" in
malloc-xkey|malloc-cachetag|malloc) storage=(-s "malloc=malloc,${MALLOC_SIZE:?}") ;;
fellow-xkey|fellow)
    : "${FELLOW_DSK:?}" "${FELLOW_MEM:?}" "${FELLOW_OBJSIZE_HINT:?}"
    storage=(-E /opt/fellow/libvmod_slash.so -s "fellow=fellow,/store/fellow.stv,$FELLOW_DSK,$FELLOW_MEM,$FELLOW_OBJSIZE_HINT")
    ;;
hogan)
    mkdir -p /store/hogan
    storage=(-E "$HOGAN_DIR/libhogan.so" -s "$(hogan_spec "${HOGAN_OBJECTS:-}")")
    ;;
*) echo "unknown CONFIG $CONFIG" >&2; exit 2 ;;
esac
# thread_pool_max stays at Vinyl's default (5000 per pool): during a store
# stall the paced driver adds connections to keep sending on time, so
# thousands of requests can be in flight. A long queue makes such a stall
# show as latency, not dropped sessions.
cmd=(vinyld -F -jnone -n /vsm/home -a "127.0.0.1:$HTTP_PORT" -T "127.0.0.1:$CLI_PORT" -S /vsm/secret
    -f /evidence/runtime.vcl "${storage[@]}"
    -p debug=none -p auto_restart=off -p thread_pools="$THREAD_POOLS" -p thread_pool_min="$THREAD_POOL_MIN"
    -p thread_queue_limit=1024)
IFS=, read -r -a pairs <<< "${VINYLD_PARAMS:-}"
for p in ${pairs[@]+"${pairs[@]}"}; do cmd+=(-p "$p"); done
printf '%q ' "${cmd[@]}" > /evidence/vinyld-command.txt
env | sort > /evidence/cache-env.txt
rm -f /vsm/start-* /vsm/exit-* /vsm/restart-go /vsm/vinyld-out
mkfifo /vsm/vinyld-out
stopping=0 child=
on_term() { stopping=1; [[ -n "$child" ]] && kill -TERM "$child" 2>/dev/null || true; }
trap on_term TERM INT
n=0
while :; do
    python3 -u /opt/harness/stamp.py /vsm/cache-stamped.log < /vsm/vinyld-out &
    stamper=$!
    run=("${cmd[@]}")
    if [[ $n -ge 2 && "$CONFIG" == hogan && -n "${HOGAN_OBJECTS_LATER:-}" ]]; then
        for i in "${!run[@]}"; do
            [[ "${run[$i]}" == hogan=hogan,* ]] && run[$i]=$(hogan_spec "$HOGAN_OBJECTS_LATER")
        done
        printf '%q ' "${run[@]}" > "/evidence/vinyld-command-$n.txt"
    fi
    date +%s.%N > "/vsm/start-$n"
    "${run[@]}" > /vsm/vinyld-out 2>&1 &
    child=$!
    # wait returns early when a trapped signal arrives; wait again until
    # vinyld has really gone.
    set +e
    wait "$child"; rc=$?
    while kill -0 "$child" 2>/dev/null; do wait "$child"; rc=$?; done
    wait "$stamper"
    set -e
    child=
    echo "$rc" > "/vsm/exit-$n"
    echo "cache-entry: vinyld start $n exited $rc" >&2
    if [[ "${RESTART_LOOP:-0}" != 1 ]]; then exit "$rc"; fi
    while [[ ! -e /vsm/restart-go ]]; do
        if [[ $stopping == 1 ]]; then exit "$rc"; fi
        sleep 0.005
    done
    rm -f /vsm/restart-go
    n=$((n+1))
done
