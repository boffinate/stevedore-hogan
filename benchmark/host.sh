#!/usr/bin/env bash
# Facts about the Docker host, for run.sh and campaign.sh. Runs in a
# container started with --privileged --pid host --network host, so /proc,
# /sys and the sockets are the host's; on a Mac that host is Docker's virtual
# machine. Usage: host.sh facts | fingerprint | busy | online | ports <port>...
set -uo pipefail

expand() { # a CPU list such as 0-3,6-9 -> one number per line
    local IFS=, part
    for part in $1; do
        if [[ $part == *-* ]]; then seq "${part%-*}" "${part#*-}"; else echo "$part"; fi
    done
}

case "${1:-}" in
facts)
    uname -a
    echo "cpus_online=$(cat /sys/devices/system/cpu/online)"
    printf 'governor='; cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown
    printf 'boost='; cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null || echo unknown
    grep -E 'MemTotal|MemAvailable|SwapTotal|SwapFree' /proc/meminfo
    lscpu 2>/dev/null | grep -E 'Model name|^CPU\(s\)|Thread|Core|Socket|MHz'
    echo "loadavg=$(cat /proc/loadavg)"
    echo "uptime_seconds=$(cut -d' ' -f1 /proc/uptime)"
    ;;
fingerprint)
    # What must not change during a campaign.
    printf 'governors=%s\n' "$(cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | sort | uniq -c | tr -s ' \n' ' ')"
    printf 'boost=%s\n' "$(cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null || echo unknown)"
    echo "cpus_online=$(cat /sys/devices/system/cpu/online)"
    ;;
busy)
    # Percent of CPU time busy over five seconds, all CPUs.
    read -r _ u1 n1 s1 i1 w1 q1 sq1 st1 _ < /proc/stat; sleep 5
    read -r _ u2 n2 s2 i2 w2 q2 sq2 st2 _ < /proc/stat
    busy=$(( (u2+n2+s2+q2+sq2+st2) - (u1+n1+s1+q1+sq1+st1) )); idle=$(( (i2+w2) - (i1+w1) ))
    echo $(( 100*busy/(busy+idle) ))
    ;;
online)
    # "yes" when every CPU of each list given is online, else the first
    # that is not.
    shift
    on=$(expand "$(cat /sys/devices/system/cpu/online)")
    for list in "$@"; do
        for c in $(expand "$list"); do
            grep -qx "$c" <<< "$on" || { echo "cpu $c"; exit 0; }
        done
    done
    echo yes
    ;;
ports)
    # The ports among those given that something listens on.
    shift
    for p in "$@"; do
        hex=$(printf ':%04X' "$p")
        if awk -v h="$hex" 'NR > 1 && $4 == "0A" && substr($2, length($2)-4) == h {f=1} END {exit !f}' /proc/net/tcp /proc/net/tcp6 2>/dev/null; then
            echo "$p"
        fi
    done
    ;;
*) echo "usage: host.sh facts | fingerprint | busy | online <cpu list>... | ports <port>..." >&2; exit 2 ;;
esac
