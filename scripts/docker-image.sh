# Sourced by the scripts/docker-*.sh, with HOGAN_DIR set: sets IMAGE to the
# build image and builds it when it is missing.
#
# The default tag carries a hash of the Dockerfile, so that after the
# Dockerfile changes the scripts build a new image and do not go on using
# one built from the old file. HOGAN_IMAGE names another image, which is
# then used as it is, and built only if no image has that name.

IMAGE=${HOGAN_IMAGE:-hogan-build:$(sha256sum < "$HOGAN_DIR/docker/build.Dockerfile" | cut -c1-12)}
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
	docker build --label ai.ephemeral=true \
	    -f "$HOGAN_DIR/docker/build.Dockerfile" -t "$IMAGE" \
	    "$HOGAN_DIR/docker" >&2
fi
