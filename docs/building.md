# Building and installing

Build and test Hogan inside Docker on Linux (or OrbStack on macOS). Hogan runs on unmodified Vinyl Cache, including distribution binary packages, with no patches to Vinyl.

Because Vinyl does not install its internal storage headers and does not check extension ABI versions at load time, always build `libhogan.so` and `libvmod_hogan.so` against the exact Vinyl source version that will load them.

## Build and test against packaged Vinyl

To build and test against stock Debian 13 Vinyl Cache binary packages:

```sh
HOGAN_DEBUG=0 scripts/docker-test-packaged.sh
```

This script installs `vinyld`, `vinyltest`, and Vinyl's bundled VMODs from the Vinyl Cache package repository, unpacks the matching source tarball to generate the private headers, verifies `vmod_abi.h` matches `vinyl-cache-dev`, compiles Hogan, and runs the full test suite (including a jailed clean-restart test).

Override `VINYL_VERSION`, `VINYL_RELEASE`, and `VINYL_SHA256` at the top of the script to target another packaged release.

### Store directory permissions with packaged Vinyl

Packaged `vinyld` runs as root and drops privileges to the `vinyl` user for the cache process. If the store directory does not exist yet, Hogan creates it as root and the cache process fails with `Permission denied`. Create and chown the directory before starting `vinyld`:

```sh
install -d -o vinyl -g vinyl /var/lib/hogan
```

## Build from a Vinyl source tree

Run these commands from the repository root. You need Docker, Git, and `sha256sum`.

1. Build the base container image `vinyl-cache-ubuntu-build:latest` (using the Dockerfile in [libvmod-cachetag](https://github.com/boffinate/libvmod-cachetag) at `docker/vinyl-cache-ubuntu-build.Dockerfile`):

   ```sh
   docker build -f ../libvmod-cachetag/docker/vinyl-cache-ubuntu-build.Dockerfile \
       -t vinyl-cache-ubuntu-build:latest ../libvmod-cachetag
   ```

2. Clone the pinned Vinyl source tree matching `VINYL_COMMIT` in `scripts/docker-test.sh` (including its VTest2 submodule):

   ```sh
   mkdir -p .work
   git clone --no-checkout https://code.vinyl-cache.org/vinyl-cache/vinyl-cache.git \
       .work/vinyl-8b4fcbe36
   git -C .work/vinyl-8b4fcbe36 checkout --detach 8b4fcbe36
   git -C .work/vinyl-8b4fcbe36 submodule update --init --recursive
   ```

3. Build and run the test suite:

   ```sh
   # Production build
   HOGAN_DEBUG=0 scripts/docker-test.sh

   # Debug build (enables internal checks and fault-injection tests)
   scripts/docker-test.sh

   # AddressSanitizer build (instruments both Vinyl and Hogan)
   HOGAN_ASAN=1 scripts/docker-test.sh
   ```

Each build writes `libhogan.so` and `libvmod_hogan.so` to its own output directory:

| Build | Hogan libraries | Vinyl installation |
|---|---|---|
| Production (`HOGAN_DEBUG=0`) | `.work/hogan-production/` | `.work/vinyl-prefix/` |
| Debug (default) | Repository root | `.work/vinyl-prefix/` |
| ASan (`HOGAN_ASAN=1`) | `.work/hogan-asan/` | `.work/vinyl-prefix-asan/` |

Keep each pair of `libhogan.so` and `libvmod_hogan.so` together, and load them only into the Vinyl build they were compiled against.

### Useful test flags

- Run specific tests: `HOGAN_TESTS='hogan_evict.vtc' HOGAN_VTC_JOBS=1 scripts/docker-test.sh`
- Verbose test logs: `HOGAN_VTC_ARGS=-v scripts/docker-test.sh`
- Rebuild cached Vinyl: `HOGAN_REBUILD_VINYL=1 scripts/docker-test.sh`
- Open a container shell: `HOGAN_SHELL=1 scripts/docker-test.sh`
- Run unit tests: `scripts/docker-test-tags.sh`, `scripts/docker-test-generations.sh`, `scripts/docker-vary-test.sh`

## Install the libraries

Use the Makefile `install` target inside the build container to stage `libhogan.so` and `libvmod_hogan.so`.

Open a container shell with `HOGAN_SHELL=1 scripts/docker-test.sh`, then run:

```sh
ROCKSDB=$(sh scripts/build-rocksdb.sh)
make VINYLSRC=/hogan/.work/vinyl-src \
    VINYLBUILD=/hogan/.work/vinyl-build \
    ROCKSDB="$ROCKSDB" O=/hogan/.work/hogan-production HOGAN_DEBUG=0 \
    PREFIX=/opt/hogan VMODDIR=/opt/hogan/lib \
    DESTDIR=/hogan/.work/package install
```

This stages `.work/package/opt/hogan/lib/libhogan.so` and `.work/package/opt/hogan/lib/libvmod_hogan.so`, matching the paths in the [README quick start](../README.md#2-run).

### Runtime dependencies

`libhogan.so` links RocksDB statically and links Snappy and the C++ runtime dynamically. On Debian and Ubuntu, install `libsnappy1v5` and `libstdc++6`.

## Bundled RocksDB and licences

Hogan builds and statically links a pinned RocksDB release defined in `rocksdb.pin` (never the system RocksDB package). All RocksDB symbols are hidden inside `libhogan.so` so they cannot conflict with other extensions loaded by Vinyl.

- `scripts/build-rocksdb.sh` downloads the tarball, verifies its SHA-256 checksum, builds RocksDB with hardware CRC32C and Snappy SST compression (uncompressed BlobDB bodies), and caches the result under `.work/rocksdb/`.
- For offline builds, place `rocksdb-<version>.tar.gz` in `.work/distfiles/` before running the build.
- `make` runs `scripts/check-build.sh` after linking to verify exported symbols, release flags, CRC instructions, and absence of a shared RocksDB dependency.
- Because `libhogan.so` embeds RocksDB (dual-licensed Apache 2.0 / GPLv2), include the upstream license notices copied into the build output's `licenses/` directory when distributing binaries.
