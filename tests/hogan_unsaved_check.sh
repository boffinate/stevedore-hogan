#!/bin/sh
# Usage: hogan_unsaved_check.sh <cache instance name> [wait]
#
# Every admission during a save stop or shutdown, and every later transition
# to unsaved storage (c_unsaved_at_end), has an outcome. A resumed object's
# failed batch copy starts another transition and another kept outcome. With "wait",
# g_unsaved_bytes must also be back to 0 within 30 s, which needs every
# such object freed by then: a test purges them first, or gives them a
# short TTL. A leak in the accounting shows as a gauge that never gets
# there.

name=$1
mode=${2:-}
i=0
while :; do
	set -- $("${HOGAN_VCACHE_STAT:-vinylstat}" -n "$name" -1 -f 'HOGAN.hogan.*unsaved*' \
	    -f HOGAN.hogan.c_disk_full | awk '{ v[$1] = $2 } END {
		p = "HOGAN.hogan."
		n = v[p "c_disk_full"] + v[p "c_unsaved_at_end"]
		n += v[p "c_stop_unsaved"]
		o = v[p "c_unsaved_kept"] + v[p "c_unsaved_resumed"]
		o += v[p "c_unsaved_transient"]
		o += v[p "c_unsaved_dropped"]
		print n, o, v[p "g_unsaved_bytes"] + 0 }')
	if [ "$1" -eq "$2" ] && { [ "$mode" != wait ] || [ "$3" -eq 0 ]; }; then
		echo "unsaved: $1 objects, $2 outcomes, bytes $3"
		exit 0
	fi
	i=$((i + 1))
	if [ $i -ge 300 ]; then
		echo "unsaved: $1 objects, $2 outcomes, bytes $3"
		"${HOGAN_VCACHE_STAT:-vinylstat}" -n "$name" -1 -f 'HOGAN.hogan.*unsaved*' \
		    -f HOGAN.hogan.c_disk_full -f HOGAN.hogan.c_late_disk_full \
		    -f HOGAN.hogan.c_late_too_big
		exit 1
	fi
	sleep 0.1
done
