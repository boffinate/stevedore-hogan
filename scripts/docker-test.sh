#!/bin/sh
# Build Vinyl and hogan inside Docker and run hogan's VTCs.
#
# Usage: scripts/docker-test.sh
#
# Environment:
#   HOGAN_TESTS         space-separated test names or globs relative to
#                       tests/ (default: hogan_*.vtc)
#   HOGAN_VTC_ARGS      vinyltest output arguments (default: -q, which
#                       prints only failing tests; "-v" logs every test)
#   HOGAN_VTC_JOBS      parallel vinyltest jobs (default: 4)
#   HOGAN_CFLAGS        CFLAGS for hogan (default: Makefile default)
#   HOGAN_REBUILD_VINYL set to 1 to discard the cached Vinyl build
#   HOGAN_IMAGE         image tag (default: hogan-build:latest)
#   HOGAN_SHELL         set to 1 to get a shell in the container instead
#
# The Vinyl build is cached under .work/ (bind-mounted at the same path in
# every run, because configure records absolute paths). Remove
# .work/vinyl-src, .work/vinyl-build and .work/vinyl-prefix, or set
# HOGAN_REBUILD_VINYL=1, to start over.

set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${HOGAN_IMAGE:-hogan-build:latest}
VINYL_COMMIT=8b4fcbe36

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
	docker build -f "$HOGAN_DIR/docker/build.Dockerfile" \
	    -t "$IMAGE" "$HOGAN_DIR/docker"
fi

if [ "${HOGAN_SHELL:-0}" = 1 ]; then
	exec docker run --rm -it -v "$HOGAN_DIR:/hogan" -w /hogan "$IMAGE" bash
fi

exec docker run --rm \
    --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" \
    -w /hogan \
    -e VINYL_COMMIT="$VINYL_COMMIT" \
    -e HOGAN_TESTS="${HOGAN_TESTS:-}" \
    -e HOGAN_VTC_ARGS="${HOGAN_VTC_ARGS:-}" \
    -e HOGAN_VTC_JOBS="${HOGAN_VTC_JOBS:-4}" \
    -e HOGAN_CFLAGS="${HOGAN_CFLAGS:-}" \
    -e HOGAN_REBUILD_VINYL="${HOGAN_REBUILD_VINYL:-0}" \
    "$IMAGE" sh -eu -c '
W=/hogan/.work
SRC=$W/vinyl-src
BLD=$W/vinyl-build
PFX=$W/vinyl-prefix
STAMP=$BLD/.hogan-installed-$VINYL_COMMIT

if [ "$HOGAN_REBUILD_VINYL" = 1 ]; then
	rm -rf "$SRC" "$BLD" "$PFX"
fi

if [ ! -f "$STAMP" ]; then
	echo "=== building Vinyl $VINYL_COMMIT (cached in $BLD)"
	rm -rf "$SRC" "$BLD" "$PFX"
	cp -a "$W/vinyl-$VINYL_COMMIT" "$SRC"
	(cd "$SRC" && ./autogen.sh >/dev/null)
	# An out-of-tree build cannot generate vtest2 version.h itself.
	make -C "$SRC/bin/vinyltest/vtest2" version.h
	mkdir -p "$BLD"
	(cd "$BLD" && CFLAGS="-O2 -g -fno-omit-frame-pointer" \
	    "$SRC/configure" --prefix="$PFX" --with-unwind \
	    --enable-developer-warnings --disable-stack-protector \
	    --with-persistent-storage >/dev/null)
	make -C "$BLD" -j"$(nproc)" >/dev/null
	make -C "$BLD" install >/dev/null
	touch "$STAMP"
fi

echo "=== building hogan"
# -B: through the bind mount, a source saved on the host a moment earlier
# can still show its old mtime, and make then kept a stale libhogan.so.
# The full build takes a few seconds.
if [ -n "$HOGAN_CFLAGS" ]; then
	make -B -C /hogan VINYLSRC="$SRC" VINYLBUILD="$BLD" CFLAGS="$HOGAN_CFLAGS"
else
	make -B -C /hogan VINYLSRC="$SRC" VINYLBUILD="$BLD"
fi

cd /hogan/tests
if [ -n "$HOGAN_TESTS" ]; then
	TESTS=$HOGAN_TESTS
else
	TESTS=$(ls hogan_*.vtc)
fi
echo "=== running: $(echo $TESTS)"
export PATH="$PFX/sbin:$PFX/bin:$PATH"
# -k keeps going after a failure so one run reports every test. -b: the
# default 1 MB log buffer overflows on the multi-megabyte body dumps.
vinyltest -k -b 128M -j"$HOGAN_VTC_JOBS" -t 300 ${HOGAN_VTC_ARGS:--q} \
    -Dlibhogan=/hogan/libhogan.so $TESTS
'
