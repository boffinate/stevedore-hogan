#!/usr/bin/env bash
# Usage: benchmark/campaign.sh <campaign name> <run list>
#
# Runs each line of the run list with run.sh, one after another. A line is
#
#   <run name> <image> <configuration> [run.py arguments...]
#
# and blank lines and lines starting with # are skipped. Interleaving two
# builds (A, B, A, B) is only a matter of the order of the lines.
#
# The campaign stops at the first run that exits non-zero, and before any
# run if the host or the harness has drifted since the start (CPU governors,
# boost, online CPUs, an image id, or the harness files and commit), or if
# the Docker host is not idle: more than IDLE_MAX_BUSY_PERCENT [5] of CPU
# time busy over five seconds, measured up to three times 20 s apart.
#
# By default the campaign detaches from the terminal and returns at once;
# CAMPAIGN_FOREGROUND=1 keeps it attached. It writes under
# $CAMPAIGNS_ROOT/<campaign name> (default .work/benchmark/campaigns):
#   runs.list     the list as given
#   host.txt      host record taken before the first run
#   fingerprint   what must not change
#   status        one line: running <run>, stopped <run> <exit>, stopped
#                 before <run>: <reason>, or done
#   <run>.exit    exit code of each run
#   <run>.host    the fingerprint and busy share measured just before the run
#   campaign.log  run.sh output of every run
# The environment is passed to run.sh unchanged (RUNS_ROOT, STORE_ROOT, CPU
# sets and so on), and recorded in host.txt.
set -uo pipefail
name=${1:?campaign name}; list=${2:?run list file}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/.." && pwd)
D=${DOCKER:-docker}
CAMPAIGNS_ROOT=${CAMPAIGNS_ROOT:-$repo/.work/benchmark/campaigns}
IDLE_MAX_BUSY_PERCENT=${IDLE_MAX_BUSY_PERCENT:-5}
dir=$CAMPAIGNS_ROOT/$name
if [[ "${CAMPAIGN_DETACHED:-}" != 1 ]]; then
    test ! -e "$dir" || { echo "$dir exists" >&2; exit 2; }
    mkdir -p "$dir"
    cp "$list" "$dir/runs.list"
    if [[ "${CAMPAIGN_FOREGROUND:-}" == 1 ]]; then
        CAMPAIGN_DETACHED=1 bash "$0" "$name" "$dir/runs.list" 2>&1 | tee "$dir/campaign.log"
        exit "${PIPESTATUS[0]}"
    fi
    detach=(nohup); command -v setsid >/dev/null && detach=(setsid nohup)
    CAMPAIGN_DETACHED=1 "${detach[@]}" bash "$0" "$name" "$dir/runs.list" > "$dir/campaign.log" 2>&1 < /dev/null &
    echo "campaign $name started as pid $!; status in $dir/status"
    exit 0
fi

images=$(awk '!/^[[:space:]]*(#|$)/ {print $2}' "$list" | sort -u)
[[ -n "$images" ]] || { echo "the run list has no runs" > "$dir/status"; exit 2; }
for i in $images; do
    $D image inspect "$i" >/dev/null 2>&1 || { echo "stopped before the first run: image $i missing" > "$dir/status"; exit 2; }
done
first=$(head -1 <<< "$images")
hostc() { $D run --rm --label ai.ephemeral=true --privileged --pid host --network host --entrypoint bash "$first" /opt/harness/host.sh "$@"; }
fingerprint() {
    hostc fingerprint
    for i in $images; do printf 'image %s=%s\n' "$i" "$($D image inspect "$i" --format '{{.Id}}')"; done
    printf 'harness=%s\n' "$(cd "$here" && sha256sum $(ls | sort) | sha256sum | cut -c1-64)"
    printf 'harness_commit=%s dirty=%s\n' "$(git -C "$repo" rev-parse HEAD)" \
        "$( { git -C "$repo" status --porcelain --untracked-files=no; git -C "$repo" status --porcelain --untracked-files=all -- benchmark; } | grep -c .)"
}
fingerprint > "$dir/fingerprint"
{
    date -u +started=%FT%TZ
    cat "$dir/fingerprint"
    echo "idle_max_busy_percent=$IDLE_MAX_BUSY_PERCENT"
    echo "--- Docker host"
    hostc facts
    echo "--- containers"
    $D ps --format '{{.Names}} {{.Image}} {{.Status}}'
    echo "--- environment"
    env | grep -E '^(RUNS_ROOT|STORE_ROOT|CACHE_CPUS|LOAD_CPUS|LOAD_GOMAXPROCS|THREAD_POOL|VINYLD_PARAMS|WORKDIR_SIZE|CACHE_MEMORY|ANALYZE_MEMORY|HTTP_PORT|ORIGIN_PORT|CONTROL_PORT|CLI_PORT|FRESHNESS_CHECK|MALLOC_|FELLOW_|HOGAN_)' | sort
    echo "idle_check_busy_percent=$(hostc busy)"
} > "$dir/host.txt" 2>&1

while read -r run image config args; do
    [[ -z "$run" || "$run" == \#* ]] && continue
    fingerprint > "$dir/$run.host"
    if ! cmp -s "$dir/fingerprint" "$dir/$run.host"; then
        echo "stopped before $run: host or harness drift" > "$dir/status"
        diff "$dir/fingerprint" "$dir/$run.host"
        exit 5
    fi
    for try in 1 2 3; do
        b=$(hostc busy)
        echo "busy_percent=$b" >> "$dir/$run.host"
        (( b <= IDLE_MAX_BUSY_PERCENT )) && break
        sleep 20
    done
    if (( b > IDLE_MAX_BUSY_PERCENT )); then
        echo "stopped before $run: host not idle (${b}% busy, limit ${IDLE_MAX_BUSY_PERCENT}%)" > "$dir/status"
        exit 5
    fi
    echo "running $run" > "$dir/status"
    echo "=== $(date -u +%FT%TZ) $run $image $config $args"
    # shellcheck disable=SC2086
    bash "$here/run.sh" "$run" "$image" "$config" $args < /dev/null
    rc=$?
    echo "$rc" > "$dir/$run.exit"
    echo "=== $(date -u +%FT%TZ) $run exit $rc"
    if [[ $rc != 0 ]]; then
        echo "stopped $run $rc" > "$dir/status"
        exit "$rc"
    fi
done < "$list"
echo done > "$dir/status"
