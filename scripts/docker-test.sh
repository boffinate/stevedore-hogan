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
#   HOGAN_CFLAGS        CFLAGS for hogan (default: Makefile default, or the
#                       ASan flags below with HOGAN_ASAN=1)
#   HOGAN_DEBUG         set to 0 to build hogan without its test-only
#                       checks (default: 1)
#   HOGAN_ASAN          set to 1 to build Vinyl and hogan with
#                       AddressSanitizer and run the tests under it
#   HOGAN_EXPERIMENT_SUITE  comma-separated RocksDB tuning options
#                       (docs/experiments.md), for example
#                       "flush_threads=1,read_filter=0", to build hogan
#                       with them as the defaults of every store, into the
#                       output directory of the other settings with
#                       -experiments added. A store's own options still
#                       win. For testing only.
#   HOGAN_CONTAINER     name for the test container (default: Docker's)
#   HOGAN_REBUILD_VINYL set to 1 to discard the cached Vinyl build
#   HOGAN_IMAGE         image to use (default: see scripts/docker-image.sh)
#   HOGAN_SHELL         set to 1 to get a shell in the container instead
#
# The Vinyl build is cached under .work/ (bind-mounted at the same path in
# every run, because configure records absolute paths). Remove
# .work/vinyl-src, .work/vinyl-build and .work/vinyl-prefix (with a -asan
# suffix for the ASan build), or set HOGAN_REBUILD_VINYL=1, to start over.
#
# RocksDB is built by scripts/build-rocksdb.sh from the tarball in
# .work/distfiles and cached under .work/rocksdb; every build of hogan here
# links that one copy, ASan included, where RocksDB itself stays
# uninstrumented.
#
# With HOGAN_ASAN=1, Vinyl itself is instrumented, not only hogan: the
# accesses that matter most are Vinyl's own reads of object attributes
# (sml_getattr(), ObjGetXID()) racing hogan's eviction. Vinyl is built
# without jemalloc so that ASan's allocator sees every allocation. hogan
# goes to .work/hogan-asan, so the tree's libhogan.so is left alone. ASan
# writes its reports to .work/asan-logs/<run>/, and the run fails if any
# appear, even when every test passed.
# Production (HOGAN_DEBUG=0) goes to .work/hogan-production; debug,
# production and ASan objects and shared libraries remain isolated.

set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/docker-image.sh"
VINYL_COMMIT=8b4fcbe36
VINYL_PATCH_DIR=$HOGAN_DIR/patches/vinyl

# The cache key covers the set of patches, so adding or removing one
# rebuilds Vinyl. With none it is "unpatched": the build is stock Vinyl.
VINYL_PATCH_ID=unpatched
if [ -d "$VINYL_PATCH_DIR" ] &&
    [ -n "$(find "$VINYL_PATCH_DIR" -name '*.patch' -type f)" ]; then
	VINYL_PATCH_ID=$(cd "$VINYL_PATCH_DIR" && \
	    find . -name '*.patch' -type f -exec sha256sum {} \; | \
	    LC_ALL=C sort | sha256sum | awk '{print $1}')
fi

if [ "${HOGAN_SHELL:-0}" = 1 ]; then
	exec docker run --rm -it --label ai.ephemeral=true \
	    -v "$HOGAN_DIR:/hogan" -w /hogan "$IMAGE" bash
fi

exec docker run --rm ${HOGAN_CONTAINER:+--name "$HOGAN_CONTAINER"} \
    --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" \
    -w /hogan \
    -e VINYL_COMMIT="$VINYL_COMMIT" \
	-e VINYL_PATCH_ID="$VINYL_PATCH_ID" \
    -e HOGAN_TESTS="${HOGAN_TESTS:-}" \
    -e HOGAN_VTC_ARGS="${HOGAN_VTC_ARGS:-}" \
    -e HOGAN_VTC_JOBS="${HOGAN_VTC_JOBS:-4}" \
    -e HOGAN_CFLAGS="${HOGAN_CFLAGS:-}" \
    -e HOGAN_ASAN="${HOGAN_ASAN:-0}" \
    -e HOGAN_EXPERIMENT_SUITE="${HOGAN_EXPERIMENT_SUITE:-}" \
    -e HOGAN_DEBUG="${HOGAN_DEBUG:-1}" \
    -e HOGAN_REBUILD_VINYL="${HOGAN_REBUILD_VINYL:-0}" \
    "$IMAGE" sh -eu -c '
W=/hogan/.work
if [ "$HOGAN_ASAN" = 1 ]; then
	SFX=-asan
	VINYL_CONF="--enable-asan --without-jemalloc"
	OUT=$W/hogan-asan
	: "${HOGAN_CFLAGS:=-O1 -g -fno-omit-frame-pointer -fsanitize=address}"
	VTC_TIMEOUT=900
else
	SFX=
	VINYL_CONF=
	OUT=/hogan
	if [ "$HOGAN_DEBUG" = 0 ]; then
		OUT=$W/hogan-production
	fi
	VTC_TIMEOUT=300
fi

if [ -n "$HOGAN_EXPERIMENT_SUITE" ]; then
	if [ "$OUT" = /hogan ]; then
		OUT=$W/hogan-experiments
	else
		OUT=$OUT-experiments
	fi
	echo "=== experiment suite: $HOGAN_EXPERIMENT_SUITE by default"
fi

SRC=$W/vinyl-src$SFX
BLD=$W/vinyl-build$SFX
PFX=$W/vinyl-prefix$SFX
STAMP=$BLD/.hogan-installed-$VINYL_COMMIT-$VINYL_PATCH_ID

if [ "$HOGAN_REBUILD_VINYL" = 1 ]; then
	rm -rf "$SRC" "$BLD" "$PFX"
fi

PATCHES=
for p in /hogan/patches/vinyl/*.patch; do
	[ -f "$p" ] && PATCHES="$PATCHES $(basename "$p")"
done
echo "=== Vinyl $VINYL_COMMIT$SFX: ${PATCHES:+patched with}${PATCHES:-unpatched}"

if [ ! -f "$STAMP" ]; then
	echo "=== building Vinyl $VINYL_COMMIT$SFX (cached in $BLD)"
	rm -rf "$SRC" "$BLD" "$PFX"
	cp -a "$W/vinyl-$VINYL_COMMIT" "$SRC"
	# The Docker seed is a copy-on-write worktree, whose .git indirection
	# names a host path, so apply the patch rather than using git apply.
	for p in /hogan/patches/vinyl/*.patch; do
		[ -f "$p" ] || continue
		echo "=== applying Vinyl patch $(basename "$p")"
		patch -d "$SRC" -p1 < "$p"
	done
	(cd "$SRC" && ./autogen.sh >/dev/null)
	# An out-of-tree build cannot generate vtest2 version.h itself.
	make -C "$SRC/bin/vinyltest/vtest2" version.h
	mkdir -p "$BLD"
	(cd "$BLD" && CFLAGS="-O2 -g -fno-omit-frame-pointer" \
	    "$SRC/configure" --prefix="$PFX" --with-unwind \
	    --enable-developer-warnings --disable-stack-protector \
	    --with-persistent-storage $VINYL_CONF >/dev/null)
	make -C "$BLD" -j"$(nproc)" >/dev/null
	make -C "$BLD" install >/dev/null
	touch "$STAMP"
fi

ROCKSDB=$(sh /hogan/scripts/build-rocksdb.sh)
# For the test helpers that open a store themselves.
export HOGAN_ROCKSDB_LIB="$ROCKSDB/tools/librocksdb.so"

echo "=== building hogan$SFX"
# -B: through the bind mount, a source saved on the host a moment earlier
# can still show its old mtime, and make then kept a stale libhogan.so.
# The full build takes a few seconds.
if [ -n "$HOGAN_CFLAGS" ]; then
	make -B -C /hogan VINYLSRC="$SRC" VINYLBUILD="$BLD" O="$OUT" \
	    ROCKSDB="$ROCKSDB" HOGAN_DEBUG="$HOGAN_DEBUG" \
	    HOGAN_EXPERIMENT_SUITE="$HOGAN_EXPERIMENT_SUITE" \
	    CFLAGS="$HOGAN_CFLAGS"
else
	make -B -C /hogan VINYLSRC="$SRC" VINYLBUILD="$BLD" O="$OUT" \
	    ROCKSDB="$ROCKSDB" HOGAN_DEBUG="$HOGAN_DEBUG" \
	    HOGAN_EXPERIMENT_SUITE="$HOGAN_EXPERIMENT_SUITE"
fi

if [ "$HOGAN_ASAN" = 1 ]; then
	ASAN_LOG=$W/asan-logs/$(date +%Y%m%d-%H%M%S)-$$
	mkdir -p "$ASAN_LOG"
	# Leak checking is off because the child exits with objects still
	# allocated. allocator_may_return_null keeps the malloc failure paths
	# in hogan reachable. The signal settings match the Vinyl CI: Vinyl
	# handles SIGSEGV and SIGBUS itself, for its stack overflow report.
	export ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:halt_on_error=1:allocator_may_return_null=1:handle_segv=0:handle_sigbus=0:use_sigaltstack=0:log_path=$ASAN_LOG/asan"
fi

KEEP_GOING=-k

cd /hogan/tests
if [ -n "$HOGAN_TESTS" ]; then
	TESTS=$HOGAN_TESTS
else
	TESTS=$(ls hogan_*.vtc)
fi
if [ "$HOGAN_DEBUG" = 0 ]; then
	# The test_* options exist only in HOGAN_DEBUG builds, so vinyld would
	# refuse them.
	KEEP=
	for t in $TESTS; do
		if grep -qE "test_[a-z_]+=" "$t"; then
			echo "=== skipping $t: its test_* options need HOGAN_DEBUG=1"
		else
			KEEP="$KEEP $t"
		fi
	done
	TESTS=$KEEP
fi
echo "=== running: $(echo $TESTS)"
export PATH="$PFX/sbin:$PFX/bin:$PATH"
# Ordinary suites collect failures; fault suites stop before another arm.
# The default 1 MB log buffer overflows on multi-megabyte body dumps.
rc=0
vinyltest $KEEP_GOING -b 128M -j"$HOGAN_VTC_JOBS" -t "$VTC_TIMEOUT" \
    ${HOGAN_VTC_ARGS:--q} -Dlibhogan="$OUT/libhogan.so" \
    -Dvmodhogan="$OUT/libvmod_hogan.so" -Drocksdb="$ROCKSDB" $TESTS || rc=$?

if [ "$HOGAN_ASAN" = 1 ]; then
	if [ -n "$(ls -A "$ASAN_LOG")" ]; then
		echo "=== ASan reports in $ASAN_LOG"
		cat "$ASAN_LOG"/*
		[ "$rc" != 0 ] || rc=1
	else
		echo "=== no ASan reports"
		rmdir "$ASAN_LOG"
	fi
fi
exit $rc
'
