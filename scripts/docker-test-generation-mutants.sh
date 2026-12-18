#!/bin/sh
# Mutate one generational-tag guarantee at a time and prove its VTC fails.
# HOGAN_MUTANTS selects a space-separated subset; the default runs them all.
set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/docker-image.sh"

exec docker run --rm --label ai.ephemeral=true -v "$HOGAN_DIR:/hogan" -w /hogan \
	-e HOGAN_MUTANTS="${HOGAN_MUTANTS:-publication history_load next_id restore_tagged queued_tags durability_ack early_view lock_order read_barrier pending_linear uncertainty_fence startup_fence ring_check exact_compare read_fail_closed}" \
    "$IMAGE" sh -ceu '
W=/hogan/.work
SRC=$W/vinyl-src
BLD=$W/vinyl-build
PFX=$W/vinyl-prefix
ROOT=$W/generation-mutants
RESULTS=$W/generation-mutants-results

if [ ! -d "$SRC" ] || [ ! -d "$BLD" ] || [ ! -x "$PFX/bin/vinyltest" ]; then
	echo "missing cached debug Vinyl build; run scripts/docker-test.sh first" >&2
	exit 2
fi

ROCKSDB=$(sh /hogan/scripts/build-rocksdb.sh)

mkdir -p "$ROOT"
mkdir -p "$RESULTS"
: >"$RESULTS/summary.log"
trap "rm -rf $ROOT" EXIT
for name in $HOGAN_MUTANTS; do
	case "$name" in
	publication|history_load|next_id|restore_tagged|queued_tags|durability_ack|early_view|lock_order|read_barrier|pending_linear|uncertainty_fence|startup_fence|ring_check|exact_compare|read_fail_closed) ;;
	*) echo "unknown mutant: $name" >&2; exit 2 ;;
	esac
done

copy_source() {
	name=$1
	dir=$ROOT/$name
	mkdir -p "$dir/scripts"
	cp -a /hogan/Makefile /hogan/rocksdb.pin /hogan/src "$dir/"
	cp -a /hogan/scripts/check-build.sh "$dir/scripts/"
	echo "$dir"
}

build() {
	dir=$1
	make -B -C "$dir" VINYLSRC="$SRC" VINYLBUILD="$BLD" ROCKSDB="$ROCKSDB" \
	    O="$dir/out" HOGAN_DEBUG=1
}

run_vtc() {
	dir=$1 tests=$2 label=$3 log=$dir/$3.log
	for test in $tests; do
		[ -f "/hogan/tests/$test" ] || { echo "missing VTC $test" >&2; exit 1; }
	done
	set +e
	(cd /hogan/tests && PATH="$PFX/sbin:$PFX/bin:$PATH" vinyltest -k -b 128M -j1 -t 60 -v \
		-Dlibhogan="$dir/out/libhogan.so" -Dvmodhogan="$dir/out/libvmod_hogan.so" \
		$tests) >"$log" 2>&1
	rc=$?
	set -e
	cp "$log" "$RESULTS/$label.log"
	printf "%s rc=%s tests=%s\n" "$label" "$rc" "$tests" >>"$RESULTS/summary.log"
	if [ "$rc" -eq 0 ]; then return 0; fi
	grep "^----" "$log" >&2 || true
	if grep -Eiq "FAIL VCL does not compile|Cannot stat file" "$log"; then
		echo "$label had a setup failure; it did not demonstrate the mutation" >&2
		exit 1
	fi
	if [ "$label" = lock_order ]; then
		if grep -A20 -F "HOGAN_LOCK_ORDER_GATE_HELD" "$log" |
		    grep -q "shell_status = 0x0000" &&
		    grep -Eq "^---- (coriginator|cwaiter) HTTP rx timeout" "$log"; then
			return 1
		fi
		echo "lock_order did not prove a request blocked after publication" >&2
		exit 1
	fi
	if [ "$label" = read_barrier ]; then
		if grep -A20 -F "HOGAN_VIEW_SYNC_GATE_HELD" "$log" | grep -q "shell_status = 0x0000" &&
		    grep -Fq "shell_exit not as expected: got 0x0001 wanted 0x0000" "$log" &&
		    grep -Fq "shell_out|HOGAN_SYNC_READER_BLOCKED" "$log"; then return 1; fi
		echo "read_barrier did not prove a reader blocked during sync" >&2
		exit 1
	fi
	if grep -Eiq "^----.*[Tt]imeout" "$log"; then
		if [ "$label" = early_view ] &&
		    grep -Eq "^----.*EXPECT resp.body \(old\) == \"new\" failed" "$log"; then
			return 1
		fi
		echo "$label timed out; it did not demonstrate the mutation" >&2
		exit 1
	fi
	return "$rc"
}

mutate() {
	name=$1 dir=$2
	python3 - "$name" "$dir/src/hogan_storage.c" "$dir/src/hogan_purge.inc" "$dir/src/hogan_stale.inc" <<"PY"
import pathlib
import sys

name = sys.argv[1]
storage, purge, stale = map(pathlib.Path, sys.argv[2:])

def replace(path, old, new):
    text = path.read_text()
    if text.count(old) != 1:
        raise SystemExit(f"{name}: missing or ambiguous anchor in {path.name}")
    path.write_text(text.replace(old, new, 1))

if name == "publication":
    replace(storage, "hogan_tag_digests_check(\n\t\t\tsc, ho->id, set_d, set_n, NULL, &set_cseq, NULL, NULL, 0) != HTG_FRESH", "0")
    replace(storage, "r_set = hogan_tag_ring_stale_locked(sc, set_cseq, fs->reservation, set_d, set_n);", "(void)set_cseq; r_set = 0;")
elif name == "history_load":
    replace(storage, "if (sc->tags.filter_enabled)\n\t\t\thogan_tag_filter_observe_purge(&sc->tags.filter, &digest, generation);", "if (0)\n\t\t\thogan_tag_filter_observe_purge(&sc->tags.filter, &digest, generation);")
elif name == "next_id":
    replace(storage, "sc->tags.gen_high >= sc->next_id", "0")
elif name == "restore_tagged":
    replace(storage, "if (ntags != 0)\n\t\thogan_flag_set(ho, HO_F_TAGGED);", "if (0)\n\t\thogan_flag_set(ho, HO_F_TAGGED);")
elif name == "queued_tags":
    replace(stale, "if (pending != NULL) {", "(void)pending; if (0) {")
elif name == "read_barrier":
    replace(purge, "PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));\n\tPTOK(pthread_mutex_unlock(&sc->tags.order_mtx));", "/* Mutant: readers wait for durable sync. */\n\tPTOK(pthread_mutex_unlock(&sc->tags.order_mtx));")
    replace(purge, "rocksdb_write(sc->db, wopt, wb, &err);", "rocksdb_write(sc->db, wopt, wb, &err);\n\tPTOK(pthread_mutex_unlock(&sc->tags.view_mtx));")
elif name == "pending_linear":
    replace(storage, "\t\tsc->tags.pending = calloc(HOGAN_PENDING_BUCKETS,",
        "\t\tsc->test_tag_pending_one_bucket = 1;\n\t\tsc->tags.pending = calloc(HOGAN_PENDING_BUCKETS,")
elif name == "durability_ack":
    replace(purge, "if (injected)", "(void)injected;\n\tif (0)")
elif name == "early_view":
    replace(purge, "sc->tags.in_flight.n = nupdates;", "sc->tags.in_flight.n = 0;")
    replace(purge, "if (sc->tags.filter_enabled)\n\t\tfor (i = 0; i < nupdates; i++)", "if (0)\n\t\tfor (i = 0; i < nupdates; i++)")
elif name == "lock_order":
    replace(purge, "PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));\n\torder_locked = 0;\n#ifdef HOGAN_DEBUG\n\tif (sc->test_tag_gen_gate != NULL)", "/* Mutant: retain the reservation barrier through synced storage. */\n#ifdef HOGAN_DEBUG\n\tif (sc->test_tag_gen_gate != NULL)")
elif name == "uncertainty_fence":
    replace(stale, "if (uncertain || startup)", "if (0)")
elif name == "startup_fence":
    replace(storage, "sc->tags.startup_unready = 1;", "sc->tags.startup_unready = 0;")
elif name == "ring_check":
    replace(storage, "r = hogan_tag_ring_stale_locked(sc, cseq0, id, digests, n);", "(void)cseq0; r = 0;")
elif name == "exact_compare":
    replace(storage, "if (id < gen) {", "(void)gen; if (0) {")
elif name == "read_fail_closed":
    replace(stale, "stale = (tv != HTG_FRESH)", "stale = (tv == HTG_STALE)")
else:
    raise SystemExit(f"unknown mutant: {name}")
PY
}

# Baselines prevent an unrelated broken VTC from looking like a caught mutant.
BASE=$(copy_source baseline)
build "$BASE"
run_vtc "$BASE" "hogan_tags_fetch_race.vtc hogan_tags_fetch_race_sync.vtc hogan_tags_empty_restart.vtc hogan_tags_restart.vtc hogan_tags_pending.vtc hogan_tags_write_fail.vtc hogan_tags_uncertain_fence.vtc hogan_tags_readiness.vtc hogan_tags_generation_order.vtc hogan_tags_sync_resident.vtc hogan_tags_sync_stub.vtc hogan_tags_deliver_race.vtc hogan_tags_304_race.vtc hogan_tags_304_race_sync.vtc hogan_disk_gen_basic.vtc hogan_disk_gen_read_fail.vtc hogan_tag_filter_collision.vtc hogan_tag_filter_crossing_purge.vtc hogan_tags_unrelated_fetch.vtc hogan_tags_pending_lookup.vtc hogan_tags_pending_collision.vtc hogan_restart_purges.vtc" baseline

# The third argument names the log when a mutant is checked more than once.
check_mutant() {
	name=$1 tests=$2 label=${3:-$1}
	case " $HOGAN_MUTANTS " in *" $name "*) ;; *) return 0 ;; esac
	dir=$(copy_source "$label")
	mutate "$name" "$dir"
	build "$dir"
	if run_vtc "$dir" "$tests" "$label"; then
		echo "$name mutant unexpectedly passed: $tests" >&2
		exit 1
	fi
	if [ "$name" = pending_linear ]; then
		if ! grep -Eq "^----.*g_test_tag_pending_lookup_max \(129\) <= 16" "$RESULTS/$name.log" ||
		    grep -Eiq "^----.*Bad exit|^----.*[Pp]anic|^----.*[Aa]ssert" "$RESULTS/$name.log"; then
			echo "pending_linear did not fail solely at the expected 129-step lookup bound" >&2
			exit 1
		fi
	fi
	if [ "$name" = lock_order ]; then
		echo "=== lock_order mutant rejected (request blocked before durability)"
	else
		echo "=== $name mutant rejected: $tests"
	fi
}

check_mutant publication "hogan_tags_fetch_race.vtc"
check_mutant history_load "hogan_restart_purges.vtc" history_load_clean
check_mutant next_id "hogan_tags_empty_restart.vtc"
check_mutant restore_tagged "hogan_tags_restart.vtc"
check_mutant queued_tags "hogan_tags_pending.vtc"
check_mutant durability_ack "hogan_tags_write_fail.vtc"
check_mutant early_view "hogan_tags_fetch_race_sync.vtc hogan_tags_304_race_sync.vtc"
check_mutant lock_order "hogan_tags_fetch_race_sync.vtc"
check_mutant read_barrier "hogan_tags_sync_resident.vtc hogan_tags_sync_stub.vtc"
check_mutant pending_linear "hogan_tags_pending_lookup.vtc"
check_mutant uncertainty_fence "hogan_tags_uncertain_fence.vtc"
check_mutant startup_fence "hogan_tags_readiness.vtc"
check_mutant ring_check "hogan_tag_filter_crossing_purge.vtc"
check_mutant exact_compare "hogan_disk_gen_basic.vtc hogan_tag_filter_collision.vtc"
check_mutant read_fail_closed "hogan_disk_gen_read_fail.vtc"
'
