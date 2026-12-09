#!/bin/sh
# Build the RocksDB named in rocksdb.pin for libhogan.so, inside the build
# container, and print the directory to pass to make as ROCKSDB=. Everything
# else goes to stderr.
#
#   ROCKSDB=$(scripts/build-rocksdb.sh)
#
# Environment:
#   HOGAN_DISTFILES      directory holding rocksdb-<version>.tar.gz (default:
#                        .work/distfiles). The tarball is downloaded into it
#                        only when it is missing, so an offline build puts
#                        the file there first.
#   HOGAN_ROCKSDB_CACHE  directory for the built copies (default:
#                        .work/rocksdb)
#
# A built copy is kept in a directory named after the version, the tarball's
# checksum, the architecture and a hash of the recipe below, so RocksDB is
# compiled once for each of those and not for each test run. It holds:
#
#   lib/librocksdb.a     static and position-independent, for libhogan.so
#   include/rocksdb/c.h  the C API hogan compiles against
#   tools/librocksdb.so  the same objects as a shared library, for the
#                        standalone tools and test helpers that open a store
#                        themselves. It is never given to vinyld.
#   licenses/            RocksDB's licence files, for binary distributions
#   stamp                what was built, as KEY=value lines for the Makefile
#   build-info.txt       the recipe, the compiler and the configuration
#                        RocksDB detected
#   build.log            the output of RocksDB's make
#
# The file "current" in the cache directory holds the name of the directory
# this script printed last. Whatever runs the built tree later, without
# this script, reads it to find tools/librocksdb.so.

set -eu

HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
DISTFILES=${HOGAN_DISTFILES:-$HOGAN_DIR/.work/distfiles}
CACHE=${HOGAN_ROCKSDB_CACHE:-$HOGAN_DIR/.work/rocksdb}

die() {
	echo "build-rocksdb: $*" >&2
	exit 1
}

. "$HOGAN_DIR/rocksdb.pin"
for v in "${ROCKSDB_VERSION:-}" "${ROCKSDB_URL:-}" "${ROCKSDB_SHA256:-}"; do
	[ -n "$v" ] || die "rocksdb.pin must set ROCKSDB_VERSION, ROCKSDB_URL and ROCKSDB_SHA256"
done

ARCH=$(uname -m)
case $ARCH in
x86_64)
	# PORTABLE=1 adds no -march on x86-64, and crc32c.cc chooses its
	# hardware CRC32C at compile time, only when both __SSE4_2__ and
	# __PCLMUL__ are defined; it has no run-time detection on x86. The
	# deprecated USE_SSE=1 would ask for them through -march=haswell, which
	# also allows AVX2 everywhere.
	ARCH_FLAGS="-msse4.2 -mpclmul"
	;;
aarch64)
	# RocksDB's Makefile adds -march=armv8-a+crc+crypto by itself. That
	# defines __ARM_FEATURE_CRC32 and __ARM_FEATURE_CRYPTO, which compile
	# the CRC and PMULL paths of crc32c_arm64.cc; each is used only after
	# a getauxval() check at run time.
	ARCH_FLAGS=
	;;
*)
	die "no hardware CRC32C flags are known for $ARCH"
	;;
esac

# The settings below are RocksDB's Makefile variables, passed through the
# environment. OPT= or CXXFLAGS= on the make command line would replace the
# Makefile's own additions, -DNDEBUG among them, so flags go in EXTRA_*,
# which the Makefile appends.
#
# The static_lib goal sets DEBUG_LEVEL=0: -DNDEBUG, which removes assertions
# and the SyncPoint hooks, and -O2 -fno-omit-frame-pointer.
#
# PORTABLE=1: no -march=native, so the library runs on machines other than
# the one that built it.
# USE_RTTI=1: a DEBUG_LEVEL=0 build otherwise adds -fno-rtti. RTTI is kept
# so that this build differs from a distribution's library, which has it,
# only in the ways listed here.
# DISABLE_WARNING_AS_ERROR=1: a compiler newer than the release has warnings
# RocksDB does not expect under -Werror.
# ROCKSDB_DISABLE_* and ROCKSDB_USE_IO_URING=0: build_detect_platform uses
# every library it finds installed, and the image has jemalloc and liburing
# for other purposes. vinyld chooses the allocator for the whole process;
# gflags and benchmark only serve RocksDB's own tools.
# ROCKSDB_NO_FAST_LINKER=1 and USE_CCACHE=0: RocksDB would use lld and
# ccache when the image has them, and the build should not depend on that.
# Of the compression libraries only Snappy is left on: hogan sets no SST
# compression, so every column family gets RocksDB's default, which is LZ4
# when it is compiled in, then Snappy, then none. With LZ4 off that is
# Snappy, which keeps the stores as they have been measured.
SETTINGS="PORTABLE=1 USE_RTTI=1 DISABLE_WARNING_AS_ERROR=1
ROCKSDB_DISABLE_JEMALLOC=1 DISABLE_JEMALLOC=1 ROCKSDB_DISABLE_TCMALLOC=1
ROCKSDB_USE_IO_URING=0 ROCKSDB_DISABLE_GFLAGS=1 ROCKSDB_DISABLE_MEMKIND=1
ROCKSDB_DISABLE_NUMA=1 ROCKSDB_DISABLE_BENCHMARK=1
ROCKSDB_DISABLE_ZLIB=1 ROCKSDB_DISABLE_BZIP=1 ROCKSDB_DISABLE_LZ4=1
ROCKSDB_DISABLE_ZSTD=1 ROCKSDB_NO_FAST_LINKER=1 USE_CCACHE=0"
# -fPIC: the archive is linked into a shared library.
# -include cstdint: some RocksDB headers use uint64_t without including
# <cstdint>, and GCC 15's libstdc++ does not include it for them.
EXTRA_CFLAGS="-fPIC${ARCH_FLAGS:+ $ARCH_FLAGS}"
EXTRA_CXXFLAGS="$EXTRA_CFLAGS -include cstdint"
# The libraries RocksDB's configuration may ask for. Anything else means
# build_detect_platform found something the settings above should have
# turned off, and libhogan.so would gain a dependency.
EXPECT_LIBS="-lsnappy"
# RocksDB's Makefile adds -g after the EXTRA flags, so it cannot be turned
# off there. vinyld copies the extension into its working directory at every
# start, so the debug sections are removed; the symbol table stays.
STRIP="strip --strip-debug"

CXX_ID=$(${CXX:-g++} --version | head -n 1)
RECIPE="goal: static_lib
settings: $(echo $SETTINGS)
EXTRA_CFLAGS: $EXTRA_CFLAGS
EXTRA_CXXFLAGS: $EXTRA_CXXFLAGS
libraries: $EXPECT_LIBS
after: $STRIP
compiler: $CXX_ID"
RECIPE_ID=$(printf '%s\n' "$RECIPE" | sha256sum | cut -c1-12)
NAME=$ROCKSDB_VERSION-$(printf %s "$ROCKSDB_SHA256" | cut -c1-12)-$ARCH-$RECIPE_ID
OUT=$CACHE/$NAME

# Rewritten only when it changes, so that a tree mounted read-only can
# still be asked which copy it uses.
record_current() {
	if [ "$(cat "$CACHE/current" 2>/dev/null)" != "$NAME" ]; then
		echo "$NAME" > "$CACHE/.current.$$"
		mv "$CACHE/.current.$$" "$CACHE/current"
	fi
}

if [ -f "$OUT/stamp" ]; then
	echo "build-rocksdb: using $OUT" >&2
	record_current
	echo "$OUT"
	exit 0
fi

TARBALL=$DISTFILES/rocksdb-$ROCKSDB_VERSION.tar.gz
# Compile in the container's own filesystem: the bind mount is much slower.
BUILD=$(mktemp -d)
STAGE=
trap 'rm -rf "$BUILD" ${STAGE:+"$STAGE"}' EXIT

sha256_of() {
	sha256sum "$1" | cut -d' ' -f1
}

if [ ! -f "$TARBALL" ]; then
	echo "build-rocksdb: $TARBALL is missing, fetching $ROCKSDB_URL" >&2
	curl -fsSL --retry 2 -o "$BUILD/download" "$ROCKSDB_URL" ||
	    die "cannot download $ROCKSDB_URL. For a build without network" \
	    "access, put the tarball (sha256 $ROCKSDB_SHA256) at $TARBALL, or" \
	    "set HOGAN_DISTFILES to the directory that holds it."
	got=$(sha256_of "$BUILD/download")
	[ "$got" = "$ROCKSDB_SHA256" ] ||
	    die "the download from $ROCKSDB_URL has sha256 $got, but" \
	    "rocksdb.pin says $ROCKSDB_SHA256; nothing was kept."
	mkdir -p "$DISTFILES"
	mv "$BUILD/download" "$TARBALL"
fi
got=$(sha256_of "$TARBALL")
[ "$got" = "$ROCKSDB_SHA256" ] ||
    die "$TARBALL has sha256 $got, but rocksdb.pin says $ROCKSDB_SHA256." \
    "Correct rocksdb.pin, or remove the file so that it is fetched again."

echo "build-rocksdb: building RocksDB $ROCKSDB_VERSION for $ARCH into $OUT" >&2
tar -xzf "$TARBALL" -C "$BUILD"
SRC=$BUILD/rocksdb-$ROCKSDB_VERSION
[ -f "$SRC/Makefile" ] || die "$TARBALL does not unpack to rocksdb-$ROCKSDB_VERSION/"

mkdir -p "$CACHE"
# shellcheck disable=SC2086
if ! (cd "$SRC" && env $SETTINGS make -j"$(nproc)" V=1 \
    EXTRA_CFLAGS="$EXTRA_CFLAGS" EXTRA_CXXFLAGS="$EXTRA_CXXFLAGS" \
    static_lib) > "$BUILD/build.log" 2>&1; then
	cp "$BUILD/build.log" "$CACHE/$NAME.failed.log"
	tail -n 40 "$BUILD/build.log" >&2
	die "RocksDB's make failed; the full output is in $CACHE/$NAME.failed.log"
fi

grep -q '^PLATFORM_CXXFLAGS=.*-DSNAPPY' "$SRC/make_config.mk" ||
    die "RocksDB's configuration did not find Snappy (is libsnappy-dev" \
    "installed?); without it new SST files would not be compressed."
LIBS=$(sed -n 's/^PLATFORM_LDFLAGS=//p' "$SRC/make_config.mk" | tr ' ' '\n' |
    grep '^-l' | grep -Ev '^-l(pthread|rt|dl)$' | tr '\n' ' ' | sed 's/ $//')
[ "$LIBS" = "$EXPECT_LIBS" ] ||
    die "RocksDB's configuration links '$LIBS', expected '$EXPECT_LIBS'."

ls -l "$SRC/librocksdb.a" >> "$BUILD/build.log"
$STRIP "$SRC/librocksdb.a"
ls -l "$SRC/librocksdb.a" >> "$BUILD/build.log"

STAGE=$(mktemp -d "$CACHE/.stage.XXXXXX")
mkdir "$STAGE/lib" "$STAGE/include" "$STAGE/include/rocksdb" "$STAGE/tools" \
    "$STAGE/licenses"
cp "$SRC/librocksdb.a" "$STAGE/lib/"
cp "$SRC/include/rocksdb/c.h" "$STAGE/include/rocksdb/"
cp "$SRC/COPYING" "$SRC/LICENSE.Apache" "$SRC/LICENSE.leveldb" "$STAGE/licenses/"
cp "$BUILD/build.log" "$STAGE/"
# shellcheck disable=SC2086
${CXX:-g++} -shared -o "$STAGE/tools/librocksdb.so" -Wl,--whole-archive \
    "$STAGE/lib/librocksdb.a" -Wl,--no-whole-archive $LIBS -pthread
{
	echo "RocksDB $ROCKSDB_VERSION, commit ${ROCKSDB_COMMIT:-not recorded}"
	echo "source: $ROCKSDB_URL"
	echo "sha256: $ROCKSDB_SHA256"
	echo "architecture: $ARCH"
	echo "$RECIPE"
	echo "--- make_config.mk, written by RocksDB's build_detect_platform"
	cat "$SRC/make_config.mk"
} > "$STAGE/build-info.txt"

sh "$HOGAN_DIR/scripts/check-build.sh" "$STAGE"

# The stamp is written last and the directory renamed into place after it,
# so an interrupted build never leaves something that looks finished.
{
	echo "BUILT_VERSION=$ROCKSDB_VERSION"
	echo "BUILT_SHA256=$ROCKSDB_SHA256"
	echo "BUILT_ARCH=$ARCH"
	echo "BUILT_RECIPE=$RECIPE_ID"
	echo "BUILT_LIBS=$LIBS"
} > "$STAGE/stamp"
chmod -R a+rX "$STAGE"
if [ -f "$OUT/stamp" ]; then
	# Another run finished the same build first.
	rm -rf "$STAGE"
else
	rm -rf "$OUT"
	mv "$STAGE" "$OUT"
fi
STAGE=
record_current
echo "$OUT"
