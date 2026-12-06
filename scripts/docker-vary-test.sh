#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
set -eu
HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${HOGAN_IMAGE:-hogan-build:latest}
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
	docker build --label ai.ephemeral=true \
	    -f "$HOGAN_DIR/docker/build.Dockerfile" -t "$IMAGE" "$HOGAN_DIR/docker"
fi
exec docker run --rm --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" -w /hogan "$IMAGE" sh -eu -c '
mkdir -p .work/vary-test
for profile in debug production asan; do
	case "$profile" in
	debug) flags="-O0 -g" ;;
	production) flags="-O2 -g" ;;
	asan) flags="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" ;;
	esac
	cc -Wall -Wextra -Werror -std=gnu11 -pthread $flags -Isrc \
	    src/hogan_vary.c tests/hogan_vary_test.c -o .work/vary-test/$profile
	.work/vary-test/$profile
done
'
