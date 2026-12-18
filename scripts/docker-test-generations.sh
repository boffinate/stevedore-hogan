#!/bin/sh
# Exercise the Vinyl-free generational tag representation and 3-partition tag
# filter inside the Hogan image so the compiler matches the supported build
# path. Neither uses RocksDB.
# HOGAN_GEN_ASAN=1 adds AddressSanitizer and UndefinedBehaviorSanitizer.
set -eu
HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/docker-image.sh"
exec docker run --rm --label ai.ephemeral=true -v "$HOGAN_DIR:/hogan" -w /hogan \
	-e HOGAN_GEN_ASAN="${HOGAN_GEN_ASAN:-0}" \
	"$IMAGE" sh -ceu '
	work=$(mktemp -d)
	trap "rm -rf $work" EXIT
if [ "$HOGAN_GEN_ASAN" = 1 ]; then
    cflags="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined"
    export ASAN_OPTIONS="detect_leaks=1:abort_on_error=1:halt_on_error=1"
else
    cflags="-O2 -g"
fi
cc $cflags -std=gnu11 -pthread -Wall -Wextra -Werror -Isrc -o "$work/hogan-generations-test" \
		src/hogan_tags.c src/hogan_generations.c src/hogan_tag_filter.c \
		tests/hogan_generations_test.c
	"$work/hogan-generations-test"
	'
