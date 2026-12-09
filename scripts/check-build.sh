#!/bin/sh
# Check what the build promises about the bundled RocksDB, inside the build
# container. Exits non-zero, naming every rule that failed.
#
#   scripts/check-build.sh ROCKSDB_DIR [LIBHOGAN LIBVMOD_HOGAN MAP]
#
# ROCKSDB_DIR is a directory written by scripts/build-rocksdb.sh. With one
# argument only the archive is checked. MAP is src/libhogan.map.
#
# The archive:
#   - has no reference to glibc's assertion handlers and defines no
#     rocksdb::SyncPoint member, so it was compiled with NDEBUG;
#   - computes CRC32C with the processor's instructions.
# libhogan.so:
#   - does not need a shared RocksDB, and imports no RocksDB symbol except
#     by weak reference. RocksDB has weak references to two functions an
#     application may define, and to the initialisers the compiler allows
#     for some thread-local variables; they stay unbound unless something
#     else in the process defines those names;
#   - defines, in its dynamic symbol table, exactly the names MAP lists as
#     global, every one of them hogan_*, and none with unique binding;
#   - exports every hogan_* function libvmod_hogan.so imports.
#
# Vinyl loads extensions with RTLD_GLOBAL, so any RocksDB symbol that
# libhogan.so exported could be bound by another library in the process, or
# be replaced by that library's own.

set -eu

[ $# -eq 1 ] || [ $# -eq 4 ] || { sed -n '5,8p' "$0" >&2; exit 2; }
ROCKSDB=$1
ARCHIVE=$ROCKSDB/lib/librocksdb.a

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
bad=0
fail() {
	echo "check-build: FAILED: $*" >&2
	bad=1
}

[ -f "$ARCHIVE" ] || { echo "check-build: no $ARCHIVE" >&2; exit 2; }

nm -C "$ARCHIVE" > "$T/archive.nm" 2>/dev/null

if grep -E ' U (__assert_fail|__assert_perror_fail|__assert)$' "$T/archive.nm" \
    > "$T/asserts"; then
	fail "$ARCHIVE has $(wc -l < "$T/asserts") references to an assertion" \
	    "handler; RocksDB was compiled without NDEBUG"
fi

# A release build still defines the free function
# rocksdb::SetupSyncPointsToMockDirectIO(), so match the class's members.
if grep 'rocksdb::SyncPoint::' "$T/archive.nm" > "$T/syncpoint"; then
	fail "$ARCHIVE has $(wc -l < "$T/syncpoint") rocksdb::SyncPoint member" \
	    "symbols; RocksDB was compiled without NDEBUG"
fi

case $(uname -m) in
x86_64)
	CRC_MEMBERS=crc32c.o
	CRC_INSN='crc32[bwlq]?'
	MUL_INSN='v?pclmul[a-z]*'
	;;
aarch64)
	CRC_MEMBERS="crc32c.o crc32c_arm64.o"
	CRC_INSN='crc32c[bhwx]'
	MUL_INSN='pmull2?'
	;;
*)
	CRC_MEMBERS=
	fail "no CRC32C instruction rule for $(uname -m)"
	;;
esac
if [ -n "$CRC_MEMBERS" ]; then
	# shellcheck disable=SC2086
	if (cd "$T" && ar x "$ARCHIVE" $CRC_MEMBERS 2>/dev/null &&
	    objdump -d --no-show-raw-insn $CRC_MEMBERS > crc.dis); then
		grep -Eq "^ *[0-9a-f]+:[[:space:]]+$CRC_INSN[[:space:]]" "$T/crc.dis" ||
		    fail "no CRC32C instruction in $CRC_MEMBERS of $ARCHIVE;" \
		    "checksums would be computed in software"
		grep -Eq "^ *[0-9a-f]+:[[:space:]]+$MUL_INSN[[:space:]]" "$T/crc.dis" ||
		    fail "no carry-less multiply instruction in $CRC_MEMBERS of" \
		    "$ARCHIVE; the CRC32C of long buffers would not be folded"
	else
		fail "cannot disassemble $CRC_MEMBERS of $ARCHIVE"
	fi
fi

if [ $# -eq 4 ]; then
	LIB=$2
	VMOD=$3
	MAP=$4

	if readelf -d "$LIB" | grep NEEDED | grep -i rocksdb > "$T/needed"; then
		fail "$LIB needs a shared RocksDB: $(cat "$T/needed")"
	fi

	if nm -D --undefined-only "$LIB" | grep -i rocksdb | grep -v ' [wv] ' \
	    > "$T/imports"; then
		fail "$LIB imports $(wc -l < "$T/imports") RocksDB symbols, the" \
		    "first: $(head -1 "$T/imports")"
	fi

	# Lowercase u is nm's letter for STB_GNU_UNIQUE. Such symbols are bound
	# process-wide even from a library loaded without RTLD_GLOBAL.
	nm -D --defined-only "$LIB" | sed 's/@.*//' > "$T/lib.nm"
	if grep ' u ' "$T/lib.nm" > "$T/unique"; then
		fail "$LIB exports $(wc -l < "$T/unique") unique symbols, the" \
		    "first: $(head -1 "$T/unique")"
	fi
	awk '{print $NF}' "$T/lib.nm" | LC_ALL=C sort -u > "$T/exported"
	sed -n '/global:/,/local:/p' "$MAP" |
	    sed -n 's/^[[:space:]]*\([A-Za-z_][A-Za-z0-9_]*\);.*/\1/p' |
	    LC_ALL=C sort -u > "$T/allowed"
	[ -s "$T/allowed" ] || fail "no global names found in $MAP"
	if grep -v '^hogan_' "$T/allowed" > "$T/foreign"; then
		fail "$MAP exports names that are not hogan_*: $(tr '\n' ' ' < "$T/foreign")"
	fi
	LC_ALL=C comm -23 "$T/exported" "$T/allowed" > "$T/extra"
	if [ -s "$T/extra" ]; then
		fail "$LIB exports $(wc -l < "$T/extra") symbols that $MAP does" \
		    "not list ($(grep -c -i rocksdb "$T/extra" || true) of them" \
		    "RocksDB's), the first: $(head -3 "$T/extra" | tr '\n' ' ')"
	fi
	LC_ALL=C comm -13 "$T/exported" "$T/allowed" > "$T/missing"
	if [ -s "$T/missing" ]; then
		fail "$LIB does not define: $(tr '\n' ' ' < "$T/missing")"
	fi
	nm -D --undefined-only "$VMOD" | awk '{print $NF}' | sed 's/@.*//' |
	    grep '^hogan_' | LC_ALL=C sort -u > "$T/wanted" || true
	LC_ALL=C comm -23 "$T/wanted" "$T/exported" > "$T/unresolved"
	if [ -s "$T/unresolved" ]; then
		fail "$VMOD imports what $LIB does not export:" \
		    "$(tr '\n' ' ' < "$T/unresolved")"
	fi
fi

[ "$bad" = 0 ] || exit 1
echo "check-build: ok" >&2
