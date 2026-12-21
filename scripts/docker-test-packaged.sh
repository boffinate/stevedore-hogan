#!/bin/sh
# Run the hogan suite against Vinyl Cache installed from binary packages:
# vinyld, vtest and Vinyl's own VMODs are the packaged files, and only
# hogan is compiled here.
#
#   scripts/docker-test-packaged.sh
#
# Vinyl does not install the storage headers hogan compiles against, so the
# release tarball the packages were built from is unpacked, configured with
# the package's configure arguments and built for the headers make
# generates. Nothing from that tree is installed or run. The script stops
# if the tree's VMOD ABI header differs from the one vinyl-cache-dev
# installs: the tree would then not be the source of the packages.
#
# Every test starts vinyld with -j none. A run of the whole suite therefore
# ends with scripts/packaged-jail-restart.sh, which fills a store, stops and
# starts again under the default jail, as the package's service runs vinyld.
#
# Environment:
#   HOGAN_DEBUG, HOGAN_TESTS, HOGAN_VTC_ARGS, HOGAN_VTC_JOBS
#                       as for scripts/docker-test.sh
#   VINYL_VERSION, VINYL_RELEASE, VINYL_SHA256
#                       the Vinyl release, its ID in the package repository
#                       and the checksum of its tarball (defaults below)
#
# The caches are in .work/packaged/, apart from those of
# scripts/docker-test.sh: RocksDB is compiled again, by this image's
# compiler.

set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
VINYL_VERSION=${VINYL_VERSION:-9.1.1}
VINYL_RELEASE=${VINYL_RELEASE:-9.1.1-r3}
VINYL_SHA256=${VINYL_SHA256:-697cf80e93d7bd107f43bb3e9ed2f17e0eb56e6eaa3f4ac4b4c51eefea008160}

IMAGE=hogan-packaged:$VINYL_RELEASE-$(sha256sum < "$HOGAN_DIR/docker/packaged.Dockerfile" | cut -c1-12)
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
	docker build --label ai.ephemeral=true \
	    --build-arg VINYL_RELEASE="$VINYL_RELEASE" \
	    -f "$HOGAN_DIR/docker/packaged.Dockerfile" -t "$IMAGE" \
	    "$HOGAN_DIR/docker" >&2
fi

exec docker run --rm --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" \
    -w /hogan \
    -e VINYL_VERSION="$VINYL_VERSION" \
    -e VINYL_RELEASE="$VINYL_RELEASE" \
    -e VINYL_SHA256="$VINYL_SHA256" \
    -e HOGAN_TESTS="${HOGAN_TESTS:-}" \
    -e HOGAN_VTC_ARGS="${HOGAN_VTC_ARGS:-}" \
    -e HOGAN_VTC_JOBS="${HOGAN_VTC_JOBS:-4}" \
    -e HOGAN_DEBUG="${HOGAN_DEBUG:-1}" \
    "$IMAGE" sh -eu -c '
W=/hogan/.work/packaged/$VINYL_RELEASE
DIST=/hogan/.work/distfiles
SRC=$W/vinyl-src
BLD=$W/vinyl-build
OUT=$W/hogan
if [ "$HOGAN_DEBUG" = 0 ]; then
	OUT=$W/hogan-production
fi
mkdir -p "$W" "$DIST" "$OUT"

echo "=== Vinyl from packages"
dpkg-query -W vinyl-cache vinyl-cache-dev
for b in vinyld vtest vinylstat; do
	p=$(command -v "$b")
	echo "$p is from $(dpkg -S "$p" | cut -d: -f1)"
done
vinyld -V 2>&1 | head -1

TGZ=$DIST/vinyl-cache-$VINYL_VERSION.tgz
if [ ! -f "$TGZ" ]; then
	curl -fsSL -o "$TGZ.part" \
	    "https://vinyl-cache.org/downloads/vinyl-cache-$VINYL_VERSION.tgz"
	mv "$TGZ.part" "$TGZ"
fi
echo "$VINYL_SHA256  $TGZ" | sha256sum -c - >/dev/null

STAMP=$BLD/.hogan-headers-$VINYL_SHA256
if [ ! -f "$STAMP" ]; then
	echo "=== building the Vinyl $VINYL_VERSION source for its headers (cached in $BLD)"
	rm -rf "$SRC" "$BLD"
	mkdir -p "$SRC" "$BLD"
	tar -xzf "$TGZ" -C "$SRC" --strip-components=1
	# The arguments of packaging/engine/vinyl/debian/rules in the
	# packaging repository, and those debhelper adds that reach config.h.
	(cd "$BLD" && "$SRC/configure" --prefix=/usr --sysconfdir=/etc \
	    --localstatedir=/var --libdir="/usr/lib/$(gcc -print-multiarch)" \
	    --with-unwind >/dev/null)
	make -C "$BLD" -j"$(nproc)" >/dev/null
	touch "$STAMP"
fi
ABI=$BLD/include/vmod_abi.h
[ -f "$ABI" ] || ABI=$SRC/include/vmod_abi.h
if ! cmp -s "$ABI" /usr/include/vinyl-cache/vmod_abi.h; then
	echo "the Vinyl source tree is not the source of the installed packages:" >&2
	diff "$ABI" /usr/include/vinyl-cache/vmod_abi.h >&2 || true
	exit 2
fi

HOGAN_ENGINE=vinyl
export HOGAN_ENGINE
. /hogan/scripts/vcache-env.sh

ROCKSDB=$(HOGAN_ROCKSDB_CACHE=$W/rocksdb sh /hogan/scripts/build-rocksdb.sh)
# For the test helpers that open a store themselves.
export HOGAN_ROCKSDB_LIB="$ROCKSDB/tools/librocksdb.so"

echo "=== building hogan against the Vinyl $VINYL_VERSION source"
make -B -C /hogan VCACHESRC="$SRC" VCACHEBUILD="$BLD" O="$OUT" \
    VMODTOOL="$VCACHE_VMODTOOL" VSCTOOL="$VCACHE_VSCTOOL" \
    VCACHEAPI_CFLAGS="$VCACHE_CFLAGS" \
    ROCKSDB="$ROCKSDB" HOGAN_DEBUG="$HOGAN_DEBUG"

cd /hogan/tests
TESTS=${HOGAN_TESTS:-$(ls hogan_*.vtc)}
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
echo "=== running with $VCACHE_BINDIR/vtest: $(echo $TESTS)"
# The default 1 MB log buffer overflows on multi-megabyte body dumps.
sh /hogan/scripts/run-vtc.sh -k -b 128M -j"$HOGAN_VTC_JOBS" -t 300 ${HOGAN_VTC_ARGS:--q} \
    -Dlibhogan="$OUT/libhogan.so" -Dvmodhogan="$OUT/libvmod_hogan.so" \
    -Drocksdb="$ROCKSDB" $TESTS

# Only after the whole suite, so that a run of chosen tests stays short.
if [ -z "$HOGAN_TESTS" ]; then
	sh -eu /hogan/scripts/packaged-jail-restart.sh "$OUT"
fi
'
