#!/bin/sh
# Exercise the independent verifier with the RocksDB that hogan is built
# with: the shared copy scripts/build-rocksdb.sh keeps for standalone tools.
set -eu
HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/docker-image.sh"
exec docker run --rm --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" -w /hogan "$IMAGE" sh -eu -c '
ROCKSDB=$(sh scripts/build-rocksdb.sh)
export HOGAN_ROCKSDB_LIB="$ROCKSDB/tools/librocksdb.so"
exec python3 -I tests/hogan_cleanup_verify_test.py
'
