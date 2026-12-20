#!/usr/bin/env bash
# Usage: inspect-static.sh <RocksDB directory> [library directory] [source tree]
# Runs in the benchmark image, whose defaults are /opt/hogan-static and
# /src/hogan. Prints what measurements rely on about libhogan.so: the
# repository's scripts/check-build.sh verdict, the dynamic exports, the
# NEEDED entries, the weak undefined RocksDB references, the CRC32C
# instructions in the archive's crc32c.o, and that the image has no RocksDB
# package and does have libsnappy1v5. build-image.sh gates on the lines of
# the form "name: value".
set -uo pipefail
rdir=${1:?RocksDB directory}
libdir=${2:-/opt/hogan-static}
src=${3:-/src/hogan}
lib=$libdir/libhogan.so
echo "rocksdb directory: $rdir"
sh "$src/scripts/check-build.sh" "$rdir" "$lib" "$libdir/libvmod_hogan.so" "$src/src/libhogan.map"
echo "check-build exit: $?"
echo "--- nm -D --defined-only"
nm -D --defined-only "$lib"
echo "dynamic defined symbols: $(nm -D --defined-only "$lib" | wc -l)"
echo "dynamic hogan_tag_ exports: $(nm -D --defined-only "$lib" | awk '$3 ~ /^hogan_tag_/' | wc -l)"
expected=$(awk '$1 ~ /^hogan_tag_.*;$/ {n++} END {print n+0}' "$src/src/libhogan.map")
actual=$(nm -D --defined-only "$lib" | awk '$3 ~ /^hogan_tag_/ {n++} END {print n+0}')
echo "expected dynamic hogan_tag_ exports: $expected"
match=no; [[ "$actual" == "$expected" ]] && match=yes
echo "dynamic hogan_tag_ exports match map: $match"
echo "--- readelf -d NEEDED"
readelf -d "$lib" | grep NEEDED
echo "NEEDED librocksdb: $(readelf -d "$lib" | grep NEEDED | grep -c librocksdb)"
echo "--- size"
stat -c 'file bytes: %s' "$lib"
size "$lib"
echo "--- weak undefined symbols (nm -D, demangled)"
nm -D -C --undefined-only "$lib" | awk '$1 == "w"'
echo "--- crc32c.o in the archive"
t=$(mktemp -d)
(cd "$t" && ar x "$rdir/lib/librocksdb.a" crc32c.o)
# Mnemonics only: symbol names such as rocksdb::crc32c would match a plain grep.
objdump -d --no-show-raw-insn "$t/crc32c.o" > "$t/dis"
echo "crc32 instructions: $(awk -F'\t' 'NF >= 2 {split($2, a, " "); if (a[1] ~ /^crc32/) n++} END {print n + 0}' "$t/dis")"
echo "pclmulqdq instructions: $(awk -F'\t' 'NF >= 2 {split($2, a, " "); if (a[1] ~ /pclmul/) n++} END {print n + 0}' "$t/dis")"
rm -rf "$t"
echo "--- packages"
echo "rocksdb packages: $(dpkg -l | grep -ci rocksdb)"
echo "libsnappy1v5 installed: $(dpkg-query -W -f='${Status}\n' libsnappy1v5 2>/dev/null | grep -c 'install ok installed')"
dpkg-query -W libsnappy1v5 libsnappy-dev libstdc++6 g++
echo "librocksdb files outside /src: $(find / -xdev -path /src -prune -o -path /proc -prune -o -name 'librocksdb*' -print 2>/dev/null | wc -l)"
echo "--- ldd"
LD_LIBRARY_PATH=/opt/vinyl/lib ldd "$lib"
