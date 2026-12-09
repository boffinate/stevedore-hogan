#!/bin/sh
# Build and run the Vinyl-independent tag parser test only inside the
# documented Hogan image. HOGAN_TAG_ASAN=1 builds the module and test with
# AddressSanitizer.
set -eu
HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/docker-image.sh"
exec docker run --rm --label ai.ephemeral=true -v "$HOGAN_DIR:/hogan" -w /hogan \
	-e HOGAN_TAG_ASAN="${HOGAN_TAG_ASAN:-0}" \
    "$IMAGE" sh -ceu '
    work=$(mktemp -d)
    trap "rm -rf $work" EXIT
    if [ "$HOGAN_TAG_ASAN" = 1 ]; then
        cflags="-O1 -g -fno-omit-frame-pointer -fsanitize=address"
        export ASAN_OPTIONS="detect_leaks=1:abort_on_error=1:halt_on_error=1"
    else
        cflags="-O2 -g"
    fi
    cc $cflags -std=gnu11 -Wall -Wextra -Werror -Isrc -o "$work/hogan-tags-test" \
        src/hogan_tags.c tests/hogan_tags_test.c
    "$work/hogan-tags-test"
'
