#!/bin/sh
# Exercise the independent verifier with the same RocksDB used by Hogan.
set -eu
HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${HOGAN_IMAGE:-hogan-build-tags:latest}
docker image inspect "$IMAGE" >/dev/null
exec docker run --rm --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" -w /hogan "$IMAGE" \
    python3 -I tests/hogan_cleanup_verify_test.py
