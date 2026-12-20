#!/usr/bin/env bash
# Runs inside the image build: Hogan from /src/hogan.tar (a git archive of
# the commit being measured), against the Vinyl source and build tree that
# build-deps.sh left in /src, linked with the RocksDB built in the layer
# before. HOGAN_DEBUG is 0 or 1. Compiles with V=1 so that build-image.sh can
# check every compile line.
set -euxo pipefail
: "${HOGAN_DEBUG:?0 or 1}"
CF="-O2 -g -fno-omit-frame-pointer"
cd /src
tar -xf hogan.tar
# The image's Vinyl is unpatched; a commit that still needs Vinyl patches
# cannot be measured with it.
test ! -e hogan/patches/vinyl
export PATH=/opt/vinyl/sbin:/opt/vinyl/bin:$PATH
export LD_LIBRARY_PATH=/opt/vinyl/lib
rocksdb=$(cat /opt/hogan-static.rocksdb)
make -C hogan VINYLSRC=/src/vinyl VINYLBUILD=/src/vinyl-build O=/opt/hogan-static ROCKSDB="$rocksdb" CFLAGS="$CF" \
    HOGAN_DEBUG="$HOGAN_DEBUG" V=1
sha256sum /opt/vinyl/sbin/vinyld /opt/vinyl/lib/libvinylapi.so.3 /opt/hogan-static/libhogan.so /opt/hogan-static/libvmod_hogan.so \
    /opt/fellow/libvmod_slash.so /opt/xkey/libvmod_xkey.so /opt/cachetag/libvmod_cachetag.so "$rocksdb/lib/librocksdb.a" > /opt/binaries.sha256
