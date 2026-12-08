#!/bin/sh
# Exercise the Vinyl-free generational tag representation inside the Hogan
# image so the compiler and RocksDB headers match the supported build path.
# HOGAN_GEN_ASAN=1 adds AddressSanitizer and UndefinedBehaviorSanitizer.
set -eu
HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${HOGAN_IMAGE:-hogan-build:latest}
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
	docker build --label ai.ephemeral=true -f "$HOGAN_DIR/docker/build.Dockerfile" -t "$IMAGE" "$HOGAN_DIR/docker"
fi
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
cc $cflags -std=gnu11 -Wall -Wextra -Werror -Isrc -o "$work/hogan-generations-test" \
		src/hogan_generations.c src/hogan_tags.c tests/hogan_generations_test.c -lrocksdb
	"$work/hogan-generations-test"
	'
