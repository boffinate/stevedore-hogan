#!/usr/bin/env bash
set -euo pipefail

evidence=${1:?evidence directory}
launcher=${2:?launcher PID}
container=${3:?campaign container name}
limit_bytes=${DIRECT_REPRO_EVIDENCE_MAX_BYTES:-10737418240}
min_free_kib=${DIRECT_REPRO_MIN_FREE_KIB:-52428800}
interval=${DIRECT_REPRO_GUARD_INTERVAL_SECONDS:-20}

stop_campaign() {
    kill "$launcher" 2>/dev/null || true
    sudo -n docker rm -f "$container" >/dev/null 2>&1 || true
}

while kill -0 "$launcher" 2>/dev/null; do
    scan_status=0
    # Passing tests remove files while du visits them. A partial scan still
    # supplies a usable total; losing the total must not silently lose the guard.
    usage=$(sudo -n du -sk "$evidence" 2>"$evidence/guard-scan.stderr") || scan_status=$?
    used_kib=$(printf '%s\n' "$usage" | awk 'END {print $1}')
    free=$(df -Pk "$evidence" | awk 'NR == 2 {print $4}') || free=
    if [[ ! "$used_kib" =~ ^[0-9]+$ || ! "$free" =~ ^[0-9]+$ ]]; then
        printf '%s RESULT=DISK_GUARD_ERROR scan_status=%s\n' "$(date -u +%FT%TZ)" "$scan_status" >> "$evidence/status"
        stop_campaign
        exit 1
    fi
    used=$((used_kib * 1024))
    if [ "$used" -gt "$limit_bytes" ] || [ "$free" -lt "$min_free_kib" ]; then
        printf '%s RESULT=DISK_GUARD evidence_bytes=%s free_kib=%s\n' "$(date -u +%FT%TZ)" "$used" "$free" >> "$evidence/status"
        stop_campaign
        exit 0
    fi
    printf '%s evidence_bytes=%s free_kib=%s scan_status=%s\n' "$(date -u +%FT%TZ)" "$used" "$free" "$scan_status" >> "$evidence/disk-guard.log"
    sleep "$interval"
done
