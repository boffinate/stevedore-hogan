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
#   HOGAN_WAL_FAULTS    set to 1 to build the one-shot WAL-sync fault shim
#                       and run selected fault fixtures sequentially
#   HOGAN_WALK_SUITE    set to off, count, kill or on to build hogan with
#                       that walk= value as the default for every store
#                       with tags= (the shipped default is on), and
#                       0.1 s in place of 60 s as the shortest gap between
#                       passes, so that walker passes run during the
#                       tests; off runs every such store without a
#                       walker. Every purge history table starts at 4
#                       slots instead of 1,024 (a store's own
#                       test_tag_history_min= still wins), so that tests
#                       rebuild it as a matter of course, and each rebuild
#                       prints "hogan: walk suite: history rebuilt" on the
#                       child's stderr for counting. The build goes to
#                       .work/hogan-walk-off for off,
#                       .work/hogan-walk-suite for count,
#                       .work/hogan-walk-kill for kill and
#                       .work/hogan-walk-on for on (with -production
#                       or -asan before -walk for those builds). For
#                       testing only: the shipped default does not change.
#   HOGAN_WAL_SUITE     set to 0 to build hogan with wal=0 as the default
#                       for every store that does not set wal=, into
#                       .work/hogan-nowal (-production or -asan before
#                       -nowal for those builds, -walk-* after it), and run
#                       the suite less the tests that need the write-ahead
#                       log (see WAL_ONLY below). For testing only.
#   HOGAN_EXPERIMENT_SUITE  comma-separated experimental options
#                       (docs/experiments.md), for example
#                       "flush_threads=2,read_filter=10", to build hogan
#                       with them as the defaults of every store, into the
#                       output directory of the other settings with
#                       -experiments added. A store's own options still
#                       win, and wal_sync_once=1 applies only to stores
#                       that run with wal=0. For testing only.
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
VINYL_PATCH=$VINYL_PATCH_DIR/0001-hash-reject-dying-rushed-objects.patch

if [ ! -f "$VINYL_PATCH" ]; then
	echo "missing required Vinyl patch: $VINYL_PATCH" >&2
	exit 2
fi

VINYL_PATCH_ID=$(find "$VINYL_PATCH_DIR" -type f -exec sha256sum {} \; | \
    LC_ALL=C sort | sha256sum | awk '{print $1}')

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
    -e HOGAN_WAL_FAULTS="${HOGAN_WAL_FAULTS:-0}" \
    -e HOGAN_WALK_SUITE="${HOGAN_WALK_SUITE:-}" \
    -e HOGAN_WAL_SUITE="${HOGAN_WAL_SUITE:-}" \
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
if [ -n "$HOGAN_WAL_SUITE" ]; then
	if [ "$HOGAN_WAL_SUITE" != 0 ]; then
		echo "HOGAN_WAL_SUITE must be 0" >&2
		exit 2
	fi
	if [ "$OUT" = /hogan ]; then
		OUT=$W/hogan-nowal
	else
		OUT=$OUT-nowal
	fi
	echo "=== wal suite: wal=0 by default"
fi
if [ -n "$HOGAN_WALK_SUITE" ]; then
	case "$HOGAN_WALK_SUITE" in
	off)	WSFX=-walk-off ;;
	count)	WSFX=-walk-suite ;;
	kill)	WSFX=-walk-kill ;;
	on)	WSFX=-walk-on ;;
	*)
		echo "HOGAN_WALK_SUITE must be off, count, kill or on" >&2
		exit 2
		;;
	esac
	if [ "$OUT" = /hogan ]; then
		OUT=$W/hogan$WSFX
	else
		OUT=$OUT$WSFX
	fi
	if [ "$HOGAN_WALK_SUITE" = off ]; then
		echo "=== walker suite: walk=off by default"
	else
		echo "=== walker suite: walk=$HOGAN_WALK_SUITE by default, 0.1 s between passes"
	fi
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

if [ ! -f "$STAMP" ]; then
	echo "=== building Vinyl $VINYL_COMMIT$SFX (cached in $BLD)"
	rm -rf "$SRC" "$BLD" "$PFX"
	cp -a "$W/vinyl-$VINYL_COMMIT" "$SRC"
	# The Docker seed is a copy-on-write worktree, whose .git indirection
	# names a host path, so apply the patch rather than using git apply.
	for p in /hogan/patches/vinyl/*.patch; do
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
	    HOGAN_WALK_SUITE="$HOGAN_WALK_SUITE" \
	    HOGAN_WAL_SUITE="$HOGAN_WAL_SUITE" \
	    HOGAN_EXPERIMENT_SUITE="$HOGAN_EXPERIMENT_SUITE" \
	    CFLAGS="$HOGAN_CFLAGS"
else
	make -B -C /hogan VINYLSRC="$SRC" VINYLBUILD="$BLD" O="$OUT" \
	    ROCKSDB="$ROCKSDB" HOGAN_DEBUG="$HOGAN_DEBUG" \
	    HOGAN_WALK_SUITE="$HOGAN_WALK_SUITE" \
	    HOGAN_WAL_SUITE="$HOGAN_WAL_SUITE" \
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
if [ "$HOGAN_WAL_FAULTS" = 1 ]; then
	# Both fault fixtures own the same arm path, so they must not overlap.
	HOGAN_VTC_JOBS=1
	VTC_TIMEOUT=90
	KEEP_GOING=
	WAL_CONTROL=$(mktemp -d "$W/wal-faults.XXXXXX")
	trap '\''rm -f "$WAL_CONTROL/arm"; rmdir "$WAL_CONTROL"'\'' EXIT
	cc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fPIC -shared -pthread \
	    -o "$OUT/.build/hogan_wal_fault.so" /hogan/tests/hogan_wal_fault.c -ldl
	sha256sum "$OUT/.build/hogan_wal_fault.so"
	export HOGAN_WAL_FAULT_CONTROL="$WAL_CONTROL/arm"
	LD_PRELOAD="$OUT/.build/hogan_wal_fault.so"
	if [ "$HOGAN_ASAN" = 1 ]; then
		LD_PRELOAD="$(cc -print-file-name=libasan.so):$LD_PRELOAD"
	fi
	export LD_PRELOAD
fi

cd /hogan/tests
if [ -n "$HOGAN_TESTS" ]; then
	TESTS=$HOGAN_TESTS
elif [ "$HOGAN_WAL_FAULTS" = 1 ]; then
	TESTS="hogan_tags_wal_sync_eio.vtc hogan_restore_delete_eio.vtc
	    hogan_walk_wal_sync_eio.vtc"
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
if [ -n "$HOGAN_WAL_SUITE" ]; then
	# These restore a store after kill -9 with test_restore_unclean=1 to
	# check what the write-ahead log brought back, where with wal=0
	# nothing reached disk (hogan_nowal_nolog.vtc), or make the walker
	# fail to sync the log, which wal=0 never does. hogan_cap_disk_full.vtc
	# never sees the directory pass its 30 MB mark (29.5 MB with wal=0),
	# most likely because its filler size counts on the space preallocated
	# for the log. Tests that set sync=1, which wal=0
	# refuses, are skipped too. A test that sets wal= runs as written.
	WAL_ONLY="hogan_ban_export_outage.vtc hogan_ban_export_race.vtc
	    hogan_cap_disk_full.vtc hogan_walk_fence.vtc
	    hogan_walk_fence_order.vtc hogan_walk_free_order.vtc
	    hogan_walk_held.vtc hogan_walk_kill9_kill.vtc
	    hogan_walk_kill9_retired.vtc hogan_walk_kill9_scanned.vtc
	    hogan_walk_kill9_started.vtc hogan_walk_kill9_synced.vtc
	    hogan_walk_kill9_written.vtc hogan_walk_meta_rewrite.vtc
	    hogan_walk_model.vtc hogan_walk_sync_fail.vtc"
	KEEP=
	for t in $TESTS; do
		skip=
		for w in $WAL_ONLY; do
			[ "$t" = "$w" ] && skip=1
		done
		if [ -z "$skip" ] && grep -q "wal=" "$t"; then
			:
		elif [ -n "$skip" ] || grep -qE "sync=1" "$t"; then
			echo "=== skipping $t: it needs the write-ahead log"
			continue
		fi
		KEEP="$KEEP $t"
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

unset LD_PRELOAD HOGAN_WAL_FAULT_CONTROL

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
