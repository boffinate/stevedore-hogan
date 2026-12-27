# Building and installing

For packaged engines, [install `vinyl-stevedore-hogan` or `varnish-stevedore-hogan` and configure the service](../README.md#quick-start). Each package includes both libraries and requires a matching runtime. The steps below cover source builds and testing.

Build and test Hogan inside Docker on Linux (or OrbStack on macOS). Hogan supports unmodified Vinyl Cache 9.1.1 and Varnish Cache 9.1.1. The source harness selects either engine. The packaged harness tests Vinyl Cache distribution packages. Both 9.1.1 engines reset an HTTP/2 stream if a read fails during delivery. With other build versions the delivery hook prepares the whole HTTP/2 body before sending headers.

Neither engine installs its internal storage headers or checks stevedore extension ABI versions at load time. Always build `libhogan.so` and `libvmod_hogan.so` against the exact engine source version that will load them. A common source tree does not make the compiled libraries interchangeable.

## Build and test against packaged Vinyl

To build and test against stock Debian 13 Vinyl Cache binary packages:

```sh
HOGAN_DEBUG=0 scripts/docker-test-packaged.sh
```

This script installs `vinyld`, `vinyltest`, and Vinyl's bundled VMODs from the Vinyl Cache package repository, unpacks the matching source tarball to generate the private headers, verifies `vmod_abi.h` matches `vinyl-cache-dev`, compiles Hogan, and runs the full test suite (including a jailed clean-restart test).

Override `VINYL_VERSION`, `VINYL_RELEASE`, and `VINYL_SHA256` at the top of the script to target another packaged release.

## Store directory permissions

The daemon starts as root and drops privileges for the cache worker. If the store directory does not exist, Hogan may create it as root and the worker will fail with `Permission denied`. [Create the directory for the worker](../README.md#2-run) before starting the service. If you override the worker account, make that user the owner.

## Build from an engine source tree

Run these commands from the repository root. You need Docker, Git, and `sha256sum`.

1. Build the base container image `vinyl-cache-ubuntu-build:latest` (using the Dockerfile in [libvmod-cachetag](https://github.com/boffinate/libvmod-cachetag) at `docker/vinyl-cache-ubuntu-build.Dockerfile`):

   ```sh
   docker build -f ../libvmod-cachetag/docker/vinyl-cache-ubuntu-build.Dockerfile \
       -t vinyl-cache-ubuntu-build:latest ../libvmod-cachetag
   ```

2. Clone the pinned source tree for each engine you want to test, including its VTest2 submodule. The defaults in `scripts/docker-test.sh` use these seeds:

   ```sh
   mkdir -p .work
   git clone --no-checkout https://code.vinyl-cache.org/vinyl-cache/vinyl-cache.git \
       .work/vinyl-0941fd91a
   git -C .work/vinyl-0941fd91a checkout --detach 0941fd91a
   git -C .work/vinyl-0941fd91a submodule update --init --recursive

   git clone --no-checkout https://github.com/varnish/varnish.git \
       .work/varnish-590f84a4f
   git -C .work/varnish-590f84a4f checkout --detach 590f84a4f
   git -C .work/varnish-590f84a4f submodule update --init --recursive
   ```

3. Build and run the same test suite on either engine. `HOGAN_ENGINE` defaults to `vinyl`; use `varnish` for Varnish Cache 9.1.1:

   ```sh
   # Production build
   HOGAN_DEBUG=0 scripts/docker-test.sh

   # Debug build (enables internal checks and fault-injection tests)
   scripts/docker-test.sh

   # AddressSanitizer build (instruments both Vinyl and Hogan)
   HOGAN_ASAN=1 scripts/docker-test.sh

   # Varnish debug and production builds
   HOGAN_ENGINE=varnish scripts/docker-test.sh
   HOGAN_ENGINE=varnish HOGAN_DEBUG=0 scripts/docker-test.sh
   ```

Each build writes `libhogan.so` and `libvmod_hogan.so` to its own output directory:

| Build | Hogan libraries | Engine installation |
|---|---|---|
| Production (`HOGAN_DEBUG=0`) | `.work/hogan-production/` | `.work/vinyl-prefix/` |
| Debug (default) | Repository root | `.work/vinyl-prefix/` |
| ASan (`HOGAN_ASAN=1`) | `.work/hogan-asan/` | `.work/vinyl-prefix-asan/` |
| Varnish debug (`HOGAN_ENGINE=varnish`) | `.work/hogan-varnish/` | `.work/varnish-prefix/` |
| Varnish production (`HOGAN_ENGINE=varnish HOGAN_DEBUG=0`) | `.work/hogan-varnish-production/` | `.work/varnish-prefix/` |
| Varnish ASan (`HOGAN_ENGINE=varnish HOGAN_ASAN=1`) | `.work/hogan-varnish-asan/` | `.work/varnish-prefix-asan/` |

Keep each pair of `libhogan.so` and `libvmod_hogan.so` together, and load them only into the engine build they were compiled against. To select another revision, create a matching `.work/<engine>-<revision>` source seed and set `HOGAN_ENGINE_COMMIT=<revision>`. Each engine has one cached normal build and one ASan build; changing the revision rebuilds that cache.

The harness uses the native VCache interface: `vtest` loads the extension published by the selected `vinylapi` or `varnishapi` SDK, and all fixtures use `vcache`. `scripts/run-vtc.sh` discovers the SDK through `PKG_CONFIG_PATH`, supplies standalone tool paths and the transaction-header name to VTCs, and exports the matching values to shell and Python helpers. The fixtures are shared directly without generated engine-specific copies. When running a fixture manually inside the container, use this wrapper instead of invoking `vinyltest` or `varnishtest` directly.

For ASan source builds, the bundled runner already contains instrumented engine code. Loading the complete SDK extension would register duplicate utility globals. The harness compiles the engine's own VTest command-registration file on its own, connecting `vcache` to the bundled implementation without linking another copy of the engine utilities. Engine and Hogan instrumentation and ASan checks remain enabled. To run an ASan fixture manually, also set `HOGAN_VTESTEXT` to the matching output directory's `libvtest_vcache_alias.so`.

The Makefile accepts `VCACHESRC` and `VCACHEBUILD` for private engine headers, plus `VMODTOOL`, `VSCTOOL` and `VCACHEAPI_CFLAGS` from the selected SDK. The Docker harness supplies these automatically. Existing callers using `VINYLSRC` and `VINYLBUILD` continue to work.

For example, to run one fixture inside a build-container shell after building Varnish:

```sh
HOGAN_ENGINE=varnish PKG_CONFIG_PATH=/hogan/.work/varnish-prefix/lib/pkgconfig \
    scripts/run-vtc.sh -Dlibhogan=/hogan/.work/hogan-varnish/libhogan.so \
    -Dvmodhogan=/hogan/.work/hogan-varnish/libvmod_hogan.so tests/hogan_basic.vtc
```

### Useful test flags

- Run specific tests: `HOGAN_TESTS='hogan_evict.vtc' HOGAN_VTC_JOBS=1 scripts/docker-test.sh`
- Verbose test logs: `HOGAN_VTC_ARGS=-v scripts/docker-test.sh`
- Rebuild the selected cached engine: `HOGAN_REBUILD_ENGINE=1 scripts/docker-test.sh` (`HOGAN_REBUILD_VINYL` remains an alias).
- Open a container shell: `HOGAN_SHELL=1 scripts/docker-test.sh`
- Run unit tests: `scripts/docker-test-tags.sh`, `scripts/docker-test-generations.sh`, `scripts/docker-vary-test.sh`

## Install the libraries

Use the Makefile `install` target inside the build container to stage `libhogan.so` and `libvmod_hogan.so`.

Open a container shell with `HOGAN_SHELL=1 scripts/docker-test.sh`, then run:

```sh
ROCKSDB=$(sh scripts/build-rocksdb.sh)
make VCACHESRC=/hogan/.work/vinyl-src \
    VCACHEBUILD=/hogan/.work/vinyl-build \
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
