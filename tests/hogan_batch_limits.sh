#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Print the writer's batch limits as "HOGAN_BATCH HOGAN_META_BATCH", read
# from the source next to the tests, so that VTCs counting batches follow
# the limits rather than repeat them. A define that is anything but a plain
# number is refused: reading the leading digits of an expression would give
# the tests a limit the writer does not use.
src=$(dirname "$0")/../src/hogan_storage.c
b=$(sed -n 's/^#define HOGAN_BATCH[[:space:]][[:space:]]*\([0-9][0-9]*\)[[:space:]]*$/\1/p' "$src")
m=$(sed -n 's/^#define HOGAN_META_BATCH[[:space:]][[:space:]]*\([0-9][0-9]*\)[[:space:]]*$/\1/p' "$src")
test -n "$b" && test -n "$m" && test "$m" -gt "$b" || {
	echo "batch limits not found as plain numbers in $src" >&2
	exit 1
}
echo "$b $m"
