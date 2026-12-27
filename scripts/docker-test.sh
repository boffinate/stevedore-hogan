#!/bin/sh
# Build the selected engine and hogan inside Docker and run shared VTCs.
#
# Usage: scripts/docker-test.sh
#
# Environment:
#   HOGAN_ENGINE        vinyl (default) or varnish
#   HOGAN_ENGINE_COMMIT source seed revision (default: pinned per engine)
#   HOGAN_REBUILD_ENGINE set to 1 to discard the selected cached engine build
#   HOGAN_TESTS         space-separated test names or globs relative to
#                       tests/ (default: hogan_*.vtc)
#   HOGAN_VTC_ARGS      vtest output arguments (default: -q, which
#                       prints only failing tests; "-v" logs every test)
#   HOGAN_VTC_JOBS      parallel vtest jobs (default: 4)
#   HOGAN_CFLAGS        CFLAGS for hogan (default: Makefile default, or the
#                       ASan flags below with HOGAN_ASAN=1)
#   HOGAN_DEBUG         set to 0 to build hogan without its test-only
#                       checks (default: 1)
#   HOGAN_ASAN          set to 1 to build the engine and hogan with
#                       AddressSanitizer and run the tests under it
#   HOGAN_EXPERIMENT_SUITE  comma-separated RocksDB tuning options,
#                       for example "flush_threads=1,read_filter=0", to build
#                       hogan with them as the defaults of every store, into
#                       the output directory of the other settings with
#                       -experiments added. A store's own options still
#                       win. For testing only.
#   HOGAN_CONTAINER     name for the test container (default: Docker's)
#   HOGAN_REBUILD_VINYL legacy alias for HOGAN_REBUILD_ENGINE
#   HOGAN_IMAGE         image to use (default: see scripts/docker-image.sh)
#   HOGAN_SHELL         set to 1 to get a shell in the container instead
#
# Engine builds are cached under .work/<engine>-{src,build,prefix}, with
# -asan for sanitizer builds. Sources come from the pinned
# .work/<engine>-<revision> seed described in docs/building.md. Set
# HOGAN_REBUILD_ENGINE=1 to discard the selected cached build.
#
# RocksDB is built by scripts/build-rocksdb.sh from the tarball in
# .work/distfiles and cached under .work/rocksdb; every build of hogan here
# links that one copy, ASan included, where RocksDB itself stays
# uninstrumented.
#
# With HOGAN_ASAN=1, the engine is instrumented along with hogan: its
# reads of object attributes (sml_getattr(), ObjGetXID()) race hogan's
# eviction. The engine is built without jemalloc so that ASan's allocator sees every allocation. hogan
# goes to .work/hogan-asan (or hogan-varnish-asan). ASan writes its reports to .work/asan-logs/<run>/, and the run fails if any
# appear, even when every test passed.
# Production and ASan outputs stay separate from debug, and Varnish
# outputs use hogan-varnish in place of hogan. See docs/building.md.

set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
HOGAN_ENGINE=${HOGAN_ENGINE:-vinyl}
case "$HOGAN_ENGINE" in
    vinyl) DEFAULT_COMMIT=0941fd91a ;;
    varnish) DEFAULT_COMMIT=590f84a4f ;;
    *) echo "unsupported HOGAN_ENGINE: $HOGAN_ENGINE (expected vinyl or varnish)" >&2; exit 2 ;;
esac
VCACHE_COMMIT=${HOGAN_ENGINE_COMMIT:-$DEFAULT_COMMIT}
case "$VCACHE_COMMIT" in
    ""|*[!0-9a-f]*) echo "HOGAN_ENGINE_COMMIT must be a hexadecimal source revision" >&2; exit 2 ;;
esac
VCACHE_PATCH_DIR=$HOGAN_DIR/patches/$HOGAN_ENGINE
. "$HOGAN_DIR/scripts/docker-image.sh"

# The cache key covers the set of patches, so adding or removing one
# rebuilds the engine. With none, the build uses unmodified engine sources.
VCACHE_PATCH_ID=unpatched
if [ -d "$VCACHE_PATCH_DIR" ] &&
    [ -n "$(find "$VCACHE_PATCH_DIR" -name '*.patch' -type f)" ]; then
	VCACHE_PATCH_ID=$(cd "$VCACHE_PATCH_DIR" && \
	    find . -name '*.patch' -type f -exec sha256sum {} \; | \
	    LC_ALL=C sort | sha256sum | awk '{print $1}')
fi

if [ "${HOGAN_SHELL:-0}" = 1 ]; then
	exec docker run --rm -it --label ai.ephemeral=true \
	    -v "$HOGAN_DIR:/hogan" -w /hogan -e HOGAN_ENGINE="$HOGAN_ENGINE" "$IMAGE" bash
fi

exec docker run --rm ${HOGAN_CONTAINER:+--name "$HOGAN_CONTAINER"} \
    --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" \
    -w /hogan \
    -e HOGAN_ENGINE="$HOGAN_ENGINE" \
    -e VCACHE_COMMIT="$VCACHE_COMMIT" \
	-e VCACHE_PATCH_ID="$VCACHE_PATCH_ID" \
    -e HOGAN_TESTS="${HOGAN_TESTS:-}" \
    -e HOGAN_VTC_ARGS="${HOGAN_VTC_ARGS:-}" \
    -e HOGAN_VTC_JOBS="${HOGAN_VTC_JOBS:-4}" \
    -e HOGAN_CFLAGS="${HOGAN_CFLAGS:-}" \
    -e HOGAN_ASAN="${HOGAN_ASAN:-0}" \
    -e HOGAN_EXPERIMENT_SUITE="${HOGAN_EXPERIMENT_SUITE:-}" \
    -e HOGAN_DEBUG="${HOGAN_DEBUG:-1}" \
    -e HOGAN_REBUILD_ENGINE="${HOGAN_REBUILD_ENGINE:-${HOGAN_REBUILD_VINYL:-0}}" \
    "$IMAGE" sh -eu -c '
W=/hogan/.work
ENGINE_SUFFIX=
[ "$HOGAN_ENGINE" = vinyl ] || ENGINE_SUFFIX=-$HOGAN_ENGINE
if [ "$HOGAN_ASAN" = 1 ]; then
    SFX=-asan
    VCACHE_CONF="--enable-asan --without-jemalloc"
    OUT=$W/hogan$ENGINE_SUFFIX-asan
    : "${HOGAN_CFLAGS:=-O1 -g -fno-omit-frame-pointer -fsanitize=address}"
    VTC_TIMEOUT=900
else
    SFX=
    VCACHE_CONF=
    OUT=/hogan
    [ "$HOGAN_ENGINE" = vinyl ] || OUT=$W/hogan$ENGINE_SUFFIX
    [ "$HOGAN_DEBUG" != 0 ] || OUT=$W/hogan$ENGINE_SUFFIX-production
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

SRC=$W/$HOGAN_ENGINE-src$SFX
BLD=$W/$HOGAN_ENGINE-build$SFX
PFX=$W/$HOGAN_ENGINE-prefix$SFX
STAMP=$BLD/.hogan-installed-$VCACHE_COMMIT-$VCACHE_PATCH_ID

if [ "$HOGAN_REBUILD_ENGINE" = 1 ]; then
	rm -rf "$SRC" "$BLD" "$PFX"
fi

PATCHES=
for p in /hogan/patches/$HOGAN_ENGINE/*.patch; do
	[ -f "$p" ] && PATCHES="$PATCHES $(basename "$p")"
done
echo "=== $HOGAN_ENGINE $VCACHE_COMMIT$SFX: ${PATCHES:+patched with}${PATCHES:-unpatched}"

if [ ! -f "$STAMP" ]; then
	echo "=== building $HOGAN_ENGINE $VCACHE_COMMIT$SFX (cached in $BLD)"
    if [ ! -d "$W/$HOGAN_ENGINE-$VCACHE_COMMIT" ]; then
        echo "missing source seed $W/$HOGAN_ENGINE-$VCACHE_COMMIT; see docs/building.md" >&2
        exit 2
    fi
    rm -rf "$SRC" "$BLD" "$PFX"
    cp -a "$W/$HOGAN_ENGINE-$VCACHE_COMMIT" "$SRC"
	# The Docker seed is a copy-on-write worktree, whose .git indirection
	# names a host path, so apply the patch rather than using git apply.
	for p in /hogan/patches/$HOGAN_ENGINE/*.patch; do
		[ -f "$p" ] || continue
		echo "=== applying $HOGAN_ENGINE patch $(basename "$p")"
		patch -d "$SRC" -p1 < "$p"
	done
	(cd "$SRC" && ./autogen.sh >/dev/null)
	# An out-of-tree build cannot generate vtest2 version.h itself.
	make -C "$SRC/bin/vinyltest/vtest2" version.h
	mkdir -p "$BLD"
	(cd "$BLD" && CFLAGS="-O2 -g -fno-omit-frame-pointer" \
	    "$SRC/configure" --prefix="$PFX" --with-unwind \
	    --enable-developer-warnings --disable-stack-protector \
	    --with-persistent-storage $VCACHE_CONF >/dev/null)
	make -C "$BLD" -j"$(nproc)" >/dev/null
	make -C "$BLD" install >/dev/null
	touch "$STAMP"
fi

export PKG_CONFIG_PATH="$PFX/lib/pkgconfig"
. /hogan/scripts/vcache-env.sh
echo "=== SDK $VCACHE_API $(pkg-config --modversion "$VCACHE_API"): $VCACHE_DAEMON"

ROCKSDB=$(sh /hogan/scripts/build-rocksdb.sh)
# For the test helpers that open a store themselves.
export HOGAN_ROCKSDB_LIB="$ROCKSDB/tools/librocksdb.so"

echo "=== building hogan$SFX"
# -B: through the bind mount, a source saved on the host a moment earlier
# can still show its old mtime, and make then kept a stale libhogan.so.
# The full build takes a few seconds.
if [ -n "$HOGAN_CFLAGS" ]; then
	make -B -C /hogan VCACHESRC="$SRC" VCACHEBUILD="$BLD" \
        VMODTOOL="$VCACHE_VMODTOOL" VSCTOOL="$VCACHE_VSCTOOL" \
        VCACHEAPI_CFLAGS="$VCACHE_CFLAGS" O="$OUT" \
	    ROCKSDB="$ROCKSDB" HOGAN_DEBUG="$HOGAN_DEBUG" \
	    HOGAN_EXPERIMENT_SUITE="$HOGAN_EXPERIMENT_SUITE" \
	    CFLAGS="$HOGAN_CFLAGS"
else
	make -B -C /hogan VCACHESRC="$SRC" VCACHEBUILD="$BLD" \
        VMODTOOL="$VCACHE_VMODTOOL" VSCTOOL="$VCACHE_VSCTOOL" \
        VCACHEAPI_CFLAGS="$VCACHE_CFLAGS" O="$OUT" \
	    ROCKSDB="$ROCKSDB" HOGAN_DEBUG="$HOGAN_DEBUG" \
	    HOGAN_EXPERIMENT_SUITE="$HOGAN_EXPERIMENT_SUITE"
fi

if [ "$HOGAN_ASAN" = 1 ]; then
	# The bundled runner exports engine commands but lacks the common alias.
	# Loading the full SDK extension duplicates instrumented utility globals;
	# its registration unit alone reuses the bundled implementation.
	HOGAN_VTESTEXT=$OUT/libvtest_vcache_alias.so
	cc $HOGAN_CFLAGS -shared -fPIC -Wall -Wextra -Werror \
	    -I"$BLD" -I"$SRC/include" -I"$SRC/bin/vinyltest/vtest2/src" \
	    "$SRC/bin/vinyltest/vtest_ext_$HOGAN_ENGINE.c" -o "$HOGAN_VTESTEXT"
	export HOGAN_VTESTEXT
	ASAN_LOG=$W/asan-logs/$HOGAN_ENGINE-$(date +%Y%m%d-%H%M%S)-$$
	mkdir -p "$ASAN_LOG"
	# Leak checking is off because the child exits with objects still
	# allocated. allocator_may_return_null keeps the malloc failure paths
	# in hogan reachable. The signal settings match upstream CI: the engine
	# handles SIGSEGV and SIGBUS itself, for its stack overflow report.
	export ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:halt_on_error=1:allocator_may_return_null=1:handle_segv=0:handle_sigbus=0:use_sigaltstack=0:log_path=$ASAN_LOG/asan"
fi

cd /hogan/tests
if [ -n "$HOGAN_TESTS" ]; then
	TESTS=$HOGAN_TESTS
else
	TESTS=$(ls hogan_*.vtc)
fi
if [ "$HOGAN_DEBUG" = 0 ]; then
	# The test_* options exist only in HOGAN_DEBUG builds, so the daemon would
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
# The default 1 MB log buffer overflows on multi-megabyte body dumps.
rc=0
sh /hogan/scripts/run-vtc.sh -k -b 128M -j"$HOGAN_VTC_JOBS" -t "$VTC_TIMEOUT" \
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
