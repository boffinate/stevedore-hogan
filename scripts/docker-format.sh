#!/bin/sh
set -eu

usage() {
	cat <<'EOF'
Usage: scripts/docker-format.sh [--check|--staged|--diff|--fix|--version|--image]

Check is the default and never writes source files. Fix rewrites tracked C
sources, headers and .inc files under src/ and tests/.
Image prints the local tooling image tag.
Staged checks the complete index, including its formatting rules.

Enable the commit hook in each clone: git config core.hooksPath .githooks
EOF
}

MODE=${1:---check}
if [ "$#" -gt 1 ]; then
	usage >&2
	exit 2
fi
case "$MODE" in
	--check|--staged|--diff|--fix|--version|--image) ;;
	--help) usage; exit 0 ;;
	*) usage >&2; exit 2 ;;
esac

HOGAN_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
# Read Git on the host: a linked worktree's .git points outside its mount.
SCRATCH=$(mktemp -d)
MANIFEST=$SCRATCH/manifest
trap 'rm -rf "$SCRATCH"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
git -C "$HOGAN_DIR" ls-files -z -- \
    'src/*.c' 'src/*.h' 'src/*.inc' \
    'tests/*.c' 'tests/*.h' 'tests/*.inc' > "$MANIFEST"

if [ "$MODE" = --staged ]; then
	# Export the index so partial staging and unstaged rules cannot mask a failure.
	git -C "$HOGAN_DIR" checkout-index --all --ignore-skip-worktree-bits \
	    --prefix="$SCRATCH/tree/"
	HOGAN_DIR=$SCRATCH/tree
	MODE=--check
fi

IMAGE=hogan-format:$(sha256sum < "$HOGAN_DIR/docker/format.Dockerfile" | cut -c1-12)
if [ "$MODE" = --image ]; then
	printf '%s\n' "$IMAGE"
	exit 0
fi

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
	docker build --label ai.ephemeral=true \
	    -f "$HOGAN_DIR/docker/format.Dockerfile" -t "$IMAGE" \
	    "$HOGAN_DIR/docker" >&2
fi

ACCESS=ro
if [ "$MODE" = --fix ]; then
	ACCESS=rw
fi
docker run --rm -i --label ai.ephemeral=true \
    --network none --read-only --tmpfs /tmp \
    --user "$(id -u):$(id -g)" \
    -v "$HOGAN_DIR:/src:$ACCESS" \
    "$IMAGE" /src/scripts/format.py "$MODE" < "$MANIFEST"
