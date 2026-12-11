#!/bin/sh
# Run tests/hogan_walk_model.vtc over many seeds, against the unchanged
# source or against walker mutants built by
# scripts/docker-test-walker-mutants.sh. The logic is in
# scripts/walker_model.py, which runs inside the build container.
#
# Environment:
#   HOGAN_MODEL_SEEDS   seeds, as "1-200" or "4 9 17" (default 1-20)
#   HOGAN_MODEL_JOBS    vinyltest processes at once, each given every
#                       JOBS-th seed (default 3)
#   HOGAN_MODEL_WALK    walk= for the store: on, kill or off (default on)
#   HOGAN_MODEL_KILLS   1 (default) for passes that kill, 0 for
#                       test_walk_nokill=1 (walk=on and walk=kill only)
#   HOGAN_MODEL_TRIM    1 uses an eight-entry history and requires a trim
#                       and non-zero history floor across the batch
#   HOGAN_MODEL_BUILDS  builds to run against: "baseline" (default) or
#                       mutant names; a missing build, or one made from
#                       other source, is rebuilt from the
#                       current source with that mutant applied
#   HOGAN_MODEL_FIRST   1 (default) stops each process at its first
#                       failing seed
#   HOGAN_MODEL_OUT     results directory under .work (default
#                       .work/walker-gate/model)
#   HOGAN_WALK_MODEL_DEBUG  1 prints each seed's full history and slowest
#                       GETs into the results
set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/docker-image.sh"

exec docker run --rm --label ai.ephemeral=true -v "$HOGAN_DIR:/hogan" -w /hogan \
    -e HOGAN_MODEL_SEEDS="${HOGAN_MODEL_SEEDS:-1-20}" \
    -e HOGAN_MODEL_JOBS="${HOGAN_MODEL_JOBS:-3}" \
    -e HOGAN_MODEL_WALK="${HOGAN_MODEL_WALK:-on}" \
    -e HOGAN_MODEL_KILLS="${HOGAN_MODEL_KILLS:-1}" \
    -e HOGAN_MODEL_TRIM="${HOGAN_MODEL_TRIM:-0}" \
    -e HOGAN_MODEL_BUILDS="${HOGAN_MODEL_BUILDS:-baseline}" \
    -e HOGAN_MODEL_FIRST="${HOGAN_MODEL_FIRST:-1}" \
    -e HOGAN_WALK_MODEL_DEBUG="${HOGAN_WALK_MODEL_DEBUG:-}" \
    -e HOGAN_MODEL_OUT="${HOGAN_MODEL_OUT:-.work/walker-gate/model}" \
    "$IMAGE" sh -ceu '
W=/hogan/.work
if [ ! -d "$W/vinyl-src" ] || [ ! -d "$W/vinyl-build" ] ||
    [ ! -x "$W/vinyl-prefix/bin/vinyltest" ]; then
	echo "missing cached debug Vinyl build; run scripts/docker-test.sh first" >&2
	exit 2
fi
ROCKSDB=$(sh /hogan/scripts/build-rocksdb.sh)
export ROCKSDB HOGAN_ROCKSDB_LIB="$ROCKSDB/tools/librocksdb.so"
export PATH="$W/vinyl-prefix/sbin:$W/vinyl-prefix/bin:$PATH"
exec python3 -B /hogan/scripts/walker_model.py
'
