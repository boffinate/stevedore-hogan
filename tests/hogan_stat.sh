#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# hogan_stat.sh INSTANCE COUNTER VALUE: wait up to 30 s for
# HOGAN.hogan.COUNTER to equal VALUE. For values a VTC computes at run
# time, which `vcache -expect` cannot take.
for i in $(seq 300); do
	got=$("${HOGAN_VCACHE_STAT:-vinylstat}" -n "$1" -1 -f "HOGAN.hogan.$2" | awk '{print $2}')
	test "$got" = "$3" && exit 0
	sleep 0.1
done
echo "$2 is $got, not $3"
exit 1
