#!/usr/bin/env bash
# Usage: benchmark/run.sh <run name> <image> <configuration> [run.py arguments...]
#
# One run: starts the cache container (vinyld alone) and the load container
# (origin, driver, sampler, run.py) from the image, runs run.py, collects
# logs and store evidence, stops the cache cleanly, removes both containers,
# the workdir volume and the store (also after a failure), then runs
# analyze.py. The configuration is malloc-xkey, malloc-cachetag, fellow-xkey, fellow, hogan or malloc.
#
# Exit code: run.py's (0 passed, 3 a check failed), 2 if the run could not
# start, 4 if the cache did not stop cleanly, 6 if the cache had mapped a
# library that is not the image's build.
#
# Everything below can be set in the environment; the default is in
# brackets. What a run used is written to <run>/run.txt.
#
#   RUNS_ROOT        run directories [.work/benchmark/runs]
#   STORE_ROOT       a directory for per-run stores, or "volume" for a Docker
#                    volume per run [.work/benchmark/store]
#   CACHE_CPUS       CPUs of the cache container, or "none" [0-3,6-9]
#   LOAD_CPUS        CPUs of the load container, or "none" [4-5,10-11]
#   LOAD_GOMAXPROCS  [the number of LOAD_CPUS, or 4 when unpinned]
#   THREAD_POOLS THREAD_POOL_MIN  [2] [300]
#   VINYLD_PARAMS    extra vinyld parameters, comma-separated name=value,
#                    added after the defaults cli_timeout=600 and, for
#                    restart runs, startup_timeout=3600 []
#   WORKDIR_SIZE     size of the tmpfs holding the workdir [2g]
#   CACHE_MEMORY     memory limit of the cache container, none if empty []
#   ANALYZE_MEMORY   memory limit of the analysis container [8g]
#   HTTP_PORT ORIGIN_PORT CONTROL_PORT CLI_PORT  [29180 29181 29182 27182]
#   FRESHNESS_CHECK  0 drops Hogan's stale() calls (negative control only) [1]
#   DOCKER           [docker]
#
# Storage, per configuration:
#   malloc-xkey, malloc  MALLOC_SIZE [32G]
#   fellow-xkey, fellow  FELLOW_DSK [192g] FELLOW_MEM [1g] FELLOW_OBJSIZE_HINT [16384]
#   hogan                HOGAN_RAM [512M]
#                        HOGAN_OPTIONS [memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey]
#                        HOGAN_DISK [192G] HOGAN_OBJECTS [6000000]
#                        (an empty HOGAN_DISK or HOGAN_OBJECTS leaves the option out)
set -uo pipefail
name=${1:?run name}; IMAGE=${2:?image}; config=${3:?configuration}; shift 3
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/.." && pwd)
D=${DOCKER:-docker}
die() { echo "run.sh: $*" >&2; exit 2; }
[[ "$name" =~ ^[A-Za-z0-9][A-Za-z0-9_.-]*$ ]] || die "a run name is letters, digits, '.', '_' and '-'"
case "$config" in malloc-xkey|malloc-cachetag|fellow-xkey|fellow|hogan|malloc) ;; *) die "configuration must be malloc-xkey, malloc-cachetag, fellow-xkey, fellow, hogan or malloc" ;; esac
RUNS_ROOT=${RUNS_ROOT:-$repo/.work/benchmark/runs}
STORE_ROOT=${STORE_ROOT:-$repo/.work/benchmark/store}
CACHE_CPUS=${CACHE_CPUS:-0-3,6-9}
LOAD_CPUS=${LOAD_CPUS:-4-5,10-11}
THREAD_POOLS=${THREAD_POOLS:-2}
THREAD_POOL_MIN=${THREAD_POOL_MIN:-300}
WORKDIR_SIZE=${WORKDIR_SIZE:-2g}
CACHE_MEMORY=${CACHE_MEMORY:-}
ANALYZE_MEMORY=${ANALYZE_MEMORY:-8g}
HTTP_PORT=${HTTP_PORT:-29180} ORIGIN_PORT=${ORIGIN_PORT:-29181} CONTROL_PORT=${CONTROL_PORT:-29182} CLI_PORT=${CLI_PORT:-27182}
FRESHNESS_CHECK=${FRESHNESS_CHECK:-1}

storage=()
case "$config" in
malloc-xkey|malloc-cachetag|malloc) storage=(MALLOC_SIZE="${MALLOC_SIZE:-32G}") ;;
fellow-xkey|fellow) storage=(FELLOW_DSK="${FELLOW_DSK:-192g}" FELLOW_MEM="${FELLOW_MEM:-1g}" FELLOW_OBJSIZE_HINT="${FELLOW_OBJSIZE_HINT:-16384}") ;;
hogan)
    hogan_opts="${HOGAN_OPTIONS-memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey}"
    hogan_objs="${HOGAN_OBJECTS-6000000}"
    if [[ " $* " =~ " --hogan-objects"[=\ ]([0-9]+)" " ]]; then
        hogan_objs="${BASH_REMATCH[1]}"
    fi
    if [[ " $* " =~ " --hogan-extra-options"[=\ ]([^[:space:]]+)" " ]]; then
        if [[ -n "$hogan_opts" ]]; then
            hogan_opts+=",${BASH_REMATCH[1]}"
        else
            hogan_opts="${BASH_REMATCH[1]}"
        fi
    fi
    storage=(HOGAN_RAM="${HOGAN_RAM:-512M}"
        HOGAN_OPTIONS="$hogan_opts"
        HOGAN_DISK="${HOGAN_DISK-192G}" HOGAN_OBJECTS="$hogan_objs")
    # The restart run's second start uses objects=N; everything else stays.
    if [[ " $* " =~ " --second-restart-objects"[=\ ]([0-9]+)" " ]]; then
        storage+=(HOGAN_OBJECTS_LATER="${BASH_REMATCH[1]}")
    fi
    ;;
esac
restart=0 vparams=cli_timeout=600
if [[ " $* " == *" --type restart "* || " $* " == *" --type=restart "* || " $* " == *" --type lifecycle "* || " $* " == *" --type=lifecycle "* ]]; then
    restart=1 vparams+=,startup_timeout=3600
fi
[[ -n "${VINYLD_PARAMS:-}" ]] && vparams+=",$VINYLD_PARAMS"

$D image inspect "$IMAGE" >/dev/null 2>&1 || die "image $IMAGE missing; build it with benchmark/build-image.sh"
# Facts about the Docker host come from a container that sees its /proc and
# /sys: on a Mac the host is Docker's virtual machine, not the Mac.
hostc() { $D run --rm --label ai.ephemeral=true --privileged --pid host --network host --entrypoint bash "$IMAGE" /opt/harness/host.sh "$@"; }
busy_ports=$(hostc ports "$HTTP_PORT" "$ORIGIN_PORT" "$CONTROL_PORT" "$CLI_PORT")
[[ -z "$busy_ports" ]] || die "port(s) $(echo $busy_ports) already in use"
cache=hogan-bench-cache load=hogan-bench-load vsm=hogan-bench-vsm-$name
for c in $cache $load; do
    $D container inspect $c >/dev/null 2>&1 && die "container $c already exists"
done

# CPU pinning. A CPU set the host cannot honour is dropped, not narrowed, and
# run.txt says so; analyze.py repeats it in every table.
expand() { local IFS=, part; for part in $1; do if [[ $part == *-* ]]; then seq "${part%-*}" "${part#*-}"; else echo "$part"; fi; done; }
pin_notes=() cache_pin=() load_pin=()
for which in cache load; do
    if [[ $which == cache ]]; then list=$CACHE_CPUS; else list=$LOAD_CPUS; fi
    if [[ "$list" == none ]]; then
        pin_notes+=("$which unpinned as asked")
        continue
    fi
    ok=$(hostc online "$list")
    if [[ "$ok" != yes ]]; then
        pin_notes+=("$which CPUs $list asked, but $ok is not online on the Docker host; $which ran unpinned")
        continue
    fi
    if [[ $which == cache ]]; then cache_pin=(--cpuset-cpus "$list"); else load_pin=(--cpuset-cpus "$list"); fi
done
if (( ${#cache_pin[@]} && ${#load_pin[@]} )); then
    shared=$(comm -12 <(expand "$CACHE_CPUS" | sort) <(expand "$LOAD_CPUS" | sort) | tr '\n' ' ')
    [[ -n "$shared" ]] && pin_notes+=("cache and load share CPUs ${shared% }")
fi
if (( ${#pin_notes[@]} )); then
    cpu_pinning="not honoured: $(IFS=';'; echo "${pin_notes[*]}")"
else
    cpu_pinning="honoured"
fi
if (( ${#load_pin[@]} )); then
    LOAD_GOMAXPROCS=${LOAD_GOMAXPROCS:-$(expand "$LOAD_CPUS" | wc -l | tr -d ' ')}
else
    LOAD_GOMAXPROCS=${LOAD_GOMAXPROCS:-4}
fi
mem=()
[[ -n "$CACHE_MEMORY" ]] && mem=(--memory "$CACHE_MEMORY" --memory-swap "$CACHE_MEMORY")

run=$RUNS_ROOT/$name
test ! -e "$run" || die "$run exists"
if [[ "$STORE_ROOT" == volume ]]; then
    store_mount=hogan-bench-store-$name
    $D volume inspect "$store_mount" >/dev/null 2>&1 && die "volume $store_mount exists"
    $D volume create --label ai.ephemeral=true "$store_mount" >/dev/null
    store_desc="docker volume $store_mount"
else
    store_mount=$STORE_ROOT/$name
    test ! -e "$store_mount" || die "$store_mount exists"
    mkdir -p "$store_mount"
    store_mount=$(cd "$store_mount" && pwd)
    store_desc=$store_mount
fi
mkdir -p "$run/cache-evidence" "$run/store-evidence"
run=$(cd "$run" && pwd)
owner="$(id -u):$(id -g)"
# Store and run files belong to root in the containers; a helper container
# reads and removes them, so the host needs no sudo.
helper() { $D run --rm --label ai.ephemeral=true --network none -v "$store_mount:/store" -v "$run:/out" --entrypoint bash "$IMAGE" -c "$1"; }

cleanup() {
    $D stop -t 5 $load >/dev/null 2>&1
    $D rm -f $cache $load >/dev/null 2>&1
    $D volume rm "$vsm" >/dev/null 2>&1
    # RocksDB's own LOG and OPTIONS, and a file listing, outlive the store.
    helper 'find /store \( -name "LOG*" -o -name "OPTIONS-*" \) -exec cp {} /out/store-evidence/ \; ;
        find /store -type f -printf "%s %b %p\n" > /out/store-evidence/files.txt' 2>/dev/null
    if [[ "$STORE_ROOT" == volume ]]; then
        $D volume rm "$store_mount" >/dev/null 2>&1
    else
        helper 'find /store -mindepth 1 -delete' 2>/dev/null
        rmdir "$store_mount" 2>/dev/null
    fi
}
trap cleanup EXIT

$D volume create --label ai.ephemeral=true --driver local --opt type=tmpfs --opt device=tmpfs --opt o=size="$WORKDIR_SIZE" "$vsm" >/dev/null
{
    printf 'run=%s\nconfig=%s\nimage=%s\n' "$name" "$config" "$IMAGE"
    $D image inspect "$IMAGE" --format 'image_id={{.Id}}'
    $D run --rm --label ai.ephemeral=true --network none --entrypoint cat "$IMAGE" /opt/build-info.txt | grep -v '^image_tag='
    printf 'store=%s\n' "$store_desc"
    printf 'cache_cpus=%s\nload_cpus=%s\ncpu_pinning=%s\nload_gomaxprocs=%s\n' "$CACHE_CPUS" "$LOAD_CPUS" "$cpu_pinning" "$LOAD_GOMAXPROCS"
    printf 'thread_pools=%s\nthread_pool_min=%s\nworkdir_size=%s\ncache_memory=%s\n' "$THREAD_POOLS" "$THREAD_POOL_MIN" "$WORKDIR_SIZE" "${CACHE_MEMORY:-none}"
    for kv in "${storage[@]}"; do printf 'storage_%s=%s\n' "$(tr '[:upper:]' '[:lower:]' <<< "${kv%%=*}")" "${kv#*=}"; done
    printf 'vinyld_params=%s\nrestart_loop=%s\nfreshness_check=%s\n' "$vparams" "$restart" "$FRESHNESS_CHECK"
    printf 'ports=%s,%s,%s,%s\n' "$HTTP_PORT" "$ORIGIN_PORT" "$CONTROL_PORT" "$CLI_PORT"
    printf 'run_args=%s\n' "$*"
    date -u +started=%FT%TZ
    $D version --format 'docker_server={{.Server.Version}} {{.Server.Os}}/{{.Server.Arch}}'
    echo '--- Docker host'
    hostc facts
} > "$run/run.txt"
envs=()
for kv in "${storage[@]}"; do envs+=(-e "$kv"); done
$D run -d --name $cache --label ai.ephemeral=true --network host ${cache_pin[@]+"${cache_pin[@]}"} ${mem[@]+"${mem[@]}"} \
    --ulimit nofile=131072:131072 --ulimit memlock=-1:-1 --security-opt seccomp=unconfined \
    -v "$vsm:/vsm" -v "$store_mount:/store" -v "$run/cache-evidence:/evidence" \
    -e CONFIG="$config" -e HTTP_PORT="$HTTP_PORT" -e CLI_PORT="$CLI_PORT" -e ORIGIN_PORT="$ORIGIN_PORT" \
    -e THREAD_POOLS="$THREAD_POOLS" -e THREAD_POOL_MIN="$THREAD_POOL_MIN" -e FRESHNESS_CHECK="$FRESHNESS_CHECK" \
    -e RESTART_LOOP=$restart -e VINYLD_PARAMS="$vparams" "${envs[@]}" \
    --entrypoint bash "$IMAGE" /opt/harness/cache-entry.sh > "$run/cache-container-id" || die "the cache container did not start"
$D run -d --name $load --label ai.ephemeral=true --network host ${load_pin[@]+"${load_pin[@]}"} \
    --privileged --pid host --cgroupns host --ulimit nofile=131072:131072 \
    -v "$vsm:/vsm" -v "$store_mount:/store:ro" -v "$run:/out" -e GOMAXPROCS="$LOAD_GOMAXPROCS" \
    --entrypoint sleep "$IMAGE" infinity > "$run/load-container-id" || die "the load container did not start"
sleep 2
mpid=$($D inspect -f '{{.State.Pid}}' $cache)
if [[ "$mpid" == 0 ]]; then
    # vinyld refused to start (for example, storage settings this host
    # cannot honour); its reason is in the cache log.
    $D logs $cache > "$run/cache.log" 2>&1
    printf 'cache_start=failed\nfinal_exit=2\n' >> "$run/run.txt"
    $D run --rm --label ai.ephemeral=true --network none -v "$run:/out" --entrypoint chown "$IMAGE" -R "$owner" /out
    grep -E '^Error: Child .* said' "$run/cache.log" | grep -v 'Child starts\|Loaded -E\|gives usage' >&2
    die "the cache exited at start; see $run/cache.log"
fi
{
    echo "container_first_pid=$mpid"
    # The CPUs a process in each container may run on. The load container
    # shares the host's cgroup namespace, so the cpuset file at its
    # /sys/fs/cgroup is the host's root and names every CPU.
    echo "cache_cpuset_effective=$($D exec $cache awk '/^Cpus_allowed_list/ {print $2}' /proc/self/status 2>/dev/null)"
    echo "load_cpuset_effective=$($D exec $load awk '/^Cpus_allowed_list/ {print $2}' /proc/self/status 2>/dev/null)"
} >> "$run/run.txt"
$D exec $load python3 -u /opt/harness/run.py --config "$config" --manager-pid "$mpid" --http-port "$HTTP_PORT" \
    --origin-port "$ORIGIN_PORT" --control-port "$CONTROL_PORT" --cli-port "$CLI_PORT" "$@" 2>&1 | tee "$run/run.log"
rc=${PIPESTATUS[0]}
echo "run_exit=$rc" >> "$run/run.txt"
# What the running cache mapped. vinyld loads renamed copies of the -E
# library and the VMODs from its workdir, so a copy is matched to its build by
# hash: every mapped file in the workdir must be one of the image's binaries,
# and each library the configuration needs must be among them.
$D exec $cache sh -c 'for p in $(pgrep -x cache-main) $(pgrep -x vinyld); do echo "pid $p $(cat /proc/$p/comm)"; done
    for f in $(cat /proc/[0-9]*/maps 2>/dev/null | awk "\$6 ~ /^\// {print \$6}" | sort -u); do echo "$(sha256sum "$f" | cut -d" " -f1) $f"; done
    echo "--- image"; cat /opt/binaries.sha256' > "$run/cache-evidence/mapped-libraries.txt" 2>&1
# Compile-time support alone does not establish successful runtime setup.
if [[ "$config" == fellow* ]]; then
    $D exec $cache sh -c 'for p in $(pgrep -x cache-main); do ls -l /proc/$p/fd; done' > "$run/cache-evidence/io-uring-fds.txt"
    if ! grep -q 'anon_inode:\[io_uring\]' "$run/cache-evidence/io-uring-fds.txt"; then
        echo 'io_uring_check=failed' >> "$run/run.txt"
        [[ "$rc" == 0 ]] && rc=6
    else
        echo 'io_uring_check=ok' >> "$run/run.txt"
    fi
fi
case "$config" in
malloc-xkey) need="libvmod_xkey.so" ;;
malloc-cachetag) need="libvmod_cachetag.so" ;;
fellow-xkey) need="libvmod_slash.so libvmod_xkey.so" ;;
fellow) need="libvmod_slash.so" ;;
hogan) need="libhogan.so libvmod_hogan.so" ;;
malloc) need="" ;;
esac
mapped_check=$(awk -v need="$need" '
    /^--- image/ { img = 1; next }
    !img && $2 ~ "^/vsm/home/(vext_cache|vmod_cache)/" { mapped[$1] = $2 }
    img { n = split($2, part, "/"); built[$1] = part[n] }
    END {
        for (h in mapped) if (!(h in built)) print "not built by the image: " mapped[h]
        k = split(need, lib, " ")
        for (i = 1; i <= k; i++) {
            found = 0
            for (h in mapped) if (built[h] == lib[i]) found = 1
            if (!found) print "not mapped: " lib[i]
        }
    }' "$run/cache-evidence/mapped-libraries.txt")
if [[ -n "$mapped_check" ]]; then
    sed 's/^/mapped_library_check=/' <<< "$mapped_check" | tee -a "$run/run.txt" >&2
    [[ "$rc" == 0 ]] && rc=6
else
    echo "mapped_library_check=ok ${need:-none needed}" >> "$run/run.txt"
fi
# A clean stop: the child stops on the CLI, then the manager exits on SIGTERM.
$D exec $load bash /opt/harness/stop-cache.sh "$CLI_PORT" "$mpid" > "$run/stop-line.txt" 2> "$run/stop.txt"
$D stop -t 120 $cache >/dev/null
$D logs $cache > "$run/cache.log" 2>&1
$D exec $load cat /vsm/cache-stamped.log > "$run/cache-stamped.log" 2>/dev/null
exit_code=$($D inspect -f '{{.State.ExitCode}}' $cache)
deaths=$(grep -cE 'died|signal=|Child not responding|Panic|Assert' "$run/cache.log")
stop_line=$(cat "$run/stop-line.txt")
echo "$stop_line cache_exit=$exit_code child_death_lines=$deaths" >> "$run/run.txt"
if [[ "$stop_line" != *stop_command_exit=0* || "$stop_line" != *manager_gone=yes* || "$deaths" != 0 ]] && [[ "$rc" == 0 ]]; then rc=4; fi
helper 'du -sb /store | cut -f1' 2>/dev/null | sed 's/^/store_apparent_bytes_at_end=/' >> "$run/run.txt"
trap - EXIT
cleanup
echo "final_exit=$rc" >> "$run/run.txt"
$D run --rm --label ai.ephemeral=true --network none -m "$ANALYZE_MEMORY" -v "$run:/out" --entrypoint python3 "$IMAGE" /opt/harness/analyze.py /out \
    > "$run/analyze.log" 2>&1 || echo "analyze failed; see $run/analyze.log" >&2
$D run --rm --label ai.ephemeral=true --network none -v "$run:/out" --entrypoint chown "$IMAGE" -R "$owner" /out
date -u +finished=%FT%TZ >> "$run/run.txt"
exit "$rc"
