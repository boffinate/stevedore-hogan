#!/bin/sh
# Usage: hogan_unsaved_check.sh <vinyl instance name> [wait]
#
# Every object created while saves were stopped (c_disk_full) or after the
# warning of a stop (c_stop_unsaved), or found unsaved at the end of its
# fetch (c_unsaved_at_end), must have exactly one outcome. With "wait", the unsaved gauges must also be back to 0 within
# 30 s, which needs every such object freed by then: a leak in the
# accounting shows as a gauge that never gets there.

name=$1
mode=${2:-}
i=0
while :; do
	set -- $(vinylstat -n "$name" -1 -f 'HOGAN.hogan.*unsaved*' \
	    -f HOGAN.hogan.c_disk_full | awk '{ v[$1] = $2 } END {
		p = "HOGAN.hogan."
		n = v[p "c_disk_full"] + v[p "c_unsaved_at_end"]
		n += v[p "c_stop_unsaved"]
		o = v[p "c_unsaved_kept"] + v[p "c_unsaved_expired"]
		o += v[p "c_unsaved_resumed"] + v[p "c_unsaved_transient"]
		o += v[p "c_unsaved_dropped"]
		print n, o, v[p "g_unsaved_bytes"] + 0,
		    v[p "g_unsaved_fetch_bytes"] + 0 }')
	if [ "$1" -eq "$2" ] &&
	    { [ "$mode" != wait ] || [ "$3" -eq 0 -a "$4" -eq 0 ]; }; then
		echo "unsaved: $1 objects, $2 outcomes, gauges $3 $4"
		exit 0
	fi
	i=$((i + 1))
	if [ $i -ge 300 ]; then
		echo "unsaved: $1 objects, $2 outcomes, gauges $3 $4"
		vinylstat -n "$name" -1 -f 'HOGAN.hogan.*unsaved*' \
		    -f HOGAN.hogan.c_disk_full -f HOGAN.hogan.c_late_disk_full \
		    -f HOGAN.hogan.c_late_too_big
		exit 1
	fi
	sleep 0.1
done
