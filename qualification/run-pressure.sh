#!/bin/sh
set -eu
cd /hogan/tests
profile=$1
prefix=/hogan/.work/vinyl-prefix
case "$profile" in
production) lib=/hogan/.work/hogan-production ;;
debug) lib=/hogan ;;
asan)
    prefix=/hogan/.work/vinyl-prefix-asan
    lib=/hogan/.work/hogan-asan
    export HOGAN_VTESTEXT="$lib/libvtest_vcache_alias.so"
    mkdir /evidence/asan-pressure
    export ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:halt_on_error=1:allocator_may_return_null=1:handle_segv=0:handle_sigbus=0:use_sigaltstack=0:log_path=/evidence/asan-pressure/asan
    ;;
*) exit 2 ;;
esac
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig"
. /hogan/scripts/vcache-env.sh
# Both fixtures audit their store with the RocksDB the tree was built with.
# The tree's scripts/build-rocksdb.sh names that copy's directory in this file.
rocksdb=$(cat /hogan/.work/rocksdb/current)
export HOGAN_ROCKSDB_LIB="/hogan/.work/rocksdb/$rocksdb/tools/librocksdb.so"
test -f "$HOGAN_ROCKSDB_LIB"
sha256sum "$lib/libhogan.so" "$lib/libvmod_hogan.so" "$prefix/sbin/vinyld"
for fixture in hogan_tags_cap_pressure.vtc hogan_tags_disk_pressure.vtc; do
    sh /hogan/scripts/run-vtc.sh -b 128M -j1 -t 90 -v -Dlibhogan="$lib/libhogan.so" -Dvmodhogan="$lib/libvmod_hogan.so" "$fixture"
done
if [ "$profile" = asan ]; then
    test -z "$(ls -A /evidence/asan-pressure)"
fi
sha256sum "$lib/libhogan.so" "$lib/libvmod_hogan.so" "$prefix/sbin/vinyld"
