#!/bin/sh
# Break one line of the walker's retirement rule at a time, rebuild, and
# show that the tests named for that line fail. The mutants and the logic
# are in scripts/walker_mutants.py, which runs inside the build container.
#
# Environment:
#   HOGAN_MUTANTS      space-separated mutant names, or "gate" (default: the
#                      mutants that must be rejected), "equivalent" (lines
#                      read to be unreachable or not needed for safety) or
#                      "all"
#   HOGAN_MUTANT_BODY  1 (default) also runs, for each mutant, copies of its
#                      tests with every counter assertion turned into a
#                      wait that cannot fail, to see whether the cache then
#                      serves a purged body; 0 skips that
#   HOGAN_MUTANT_JOBS  tests run at once, each in its own vinyltest -j1
#                      (default 3)
#   HOGAN_MUTANT_REPEAT runs every test, baseline and mutant, this many
#                      times against one build (default 1); a test rejects
#                      its mutant only if it fails every time
#   HOGAN_MUTANT_BUILD where mutant builds go, under the tree (default
#                      .work/walker-gate/build)
#   HOGAN_MUTANT_OUT   results directory under .work (default
#                      .work/walker-gate/mutants)
#   HOGAN_MUTANT_SELFTEST  1 runs the result-classification checks only
#
# Every build goes to <HOGAN_MUTANT_BUILD>/<mutant>/out, never to the
# libraries scripts/docker-test.sh writes. Exits non-zero unless every
# mutant run is rejected by its named tests.
set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/docker-image.sh"

exec docker run --rm --label ai.ephemeral=true -v "$HOGAN_DIR:/hogan" -w /hogan \
    -e HOGAN_MUTANTS="${HOGAN_MUTANTS:-gate}" \
    -e HOGAN_MUTANT_BODY="${HOGAN_MUTANT_BODY:-1}" \
    -e HOGAN_MUTANT_JOBS="${HOGAN_MUTANT_JOBS:-3}" \
    -e HOGAN_MUTANT_REPEAT="${HOGAN_MUTANT_REPEAT:-1}" \
    -e HOGAN_MUTANT_BUILD="${HOGAN_MUTANT_BUILD:-.work/walker-gate/build}" \
    -e HOGAN_MUTANT_OUT="${HOGAN_MUTANT_OUT:-.work/walker-gate/mutants}" \
    -e HOGAN_MUTANT_SELFTEST="${HOGAN_MUTANT_SELFTEST:-0}" \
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
exec python3 -B /hogan/scripts/walker_mutants.py
'
