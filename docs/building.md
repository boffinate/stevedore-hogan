# Building and testing

Build and test Hogan inside Docker on Linux or through OrbStack. Do not use a host-local autotools build for verification. Hogan uses private Vinyl storage headers, so build it against the exact Vinyl source and build tree that will load it.

## Prepare the Docker environment

Run the commands below from the Hogan repository root. You need Docker, Git and the shell utilities used by the scripts, including `sha256sum`. Compilers and build dependencies belong in the container.

The harness currently expects two inputs that it does not create itself:

1. A local image named `vinyl-cache-ubuntu-build:latest`. The workspace uses the recipe in the separate [libvmod-cachetag repository](https://github.com/boffinate/libvmod-cachetag), at `docker/vinyl-cache-ubuntu-build.Dockerfile`.
2. A clean Vinyl source tree at `.work/vinyl-8b4fcbe36`, matching `VINYL_COMMIT` in `scripts/docker-test.sh`. Use unpatched source: the harness copies it and applies every patch in `patches/vinyl/`, currently `0001-hash-reject-dying-rushed-objects.patch` and `0002-object-publication-rejection-flag.patch`.

With a sibling `libvmod-cachetag/` checkout, build the base image:

```sh
docker build --label ai.ephemeral=true \
    -f ../libvmod-cachetag/docker/vinyl-cache-ubuntu-build.Dockerfile \
    -t vinyl-cache-ubuntu-build:latest ../libvmod-cachetag
```

Prepare a fresh Vinyl source seed, including its pinned VTest2 submodule:

```sh
mkdir -p .work
git clone --no-checkout https://code.vinyl-cache.org/vinyl-cache/vinyl-cache.git \
    .work/vinyl-8b4fcbe36
git -C .work/vinyl-8b4fcbe36 checkout --detach 8b4fcbe36
git -C .work/vinyl-8b4fcbe36 submodule update --init --recursive
```

The seed directory must be absent before cloning. A plain `git archive` omits the VTest2 submodule, so it is not sufficient. If the harness pin changes, prepare the corresponding source directory before building.

The first test invocation builds the Hogan image from `docker/build.Dockerfile`. Its tag is `hogan-build:` followed by the first 12 characters of that Dockerfile’s SHA-256. Set `HOGAN_IMAGE` to use another prepared image. Scripts label temporary images and containers `ai.ephemeral=true`; containers use `--rm`. After a one-off session, remove only the images you built for that session, once no other work needs them.

## Build and run the tests

```sh
HOGAN_DEBUG=0 scripts/docker-test.sh
scripts/docker-test.sh
HOGAN_ASAN=1 scripts/docker-test.sh
```

The first command builds production Hogan and runs eligible VTCs from `tests/`. The second enables debug checks and fault switches. The third instruments both Vinyl and Hogan with AddressSanitizer; its RocksDB copy remains uninstrumented. ASan runs fail if reports appear, even when the VTCs pass.

| Build | Hogan output | Vinyl installation |
|---|---|---|
| Production | `.work/hogan-production/` | `.work/vinyl-prefix/` |
| Debug | Repository root | `.work/vinyl-prefix/` |
| ASan | `.work/hogan-asan/` | `.work/vinyl-prefix-asan/` |

Each output contains `libhogan.so` and `libvmod_hogan.so`. Keep the libraries together and use the Vinyl binary built with them. The harness isolates Hogan outputs by build mode and caches Vinyl builds under `.work/`.

To run selected tests or change parallelism:

```sh
HOGAN_TESTS='hogan_evict.vtc' HOGAN_VTC_JOBS=1 scripts/docker-test.sh
```

`HOGAN_TESTS` accepts space-separated test names or globs relative to `tests/`. `HOGAN_VTC_ARGS=-v` enables verbose test output. `HOGAN_REBUILD_VINYL=1` discards and rebuilds the cached Vinyl source, build and installation for the selected sanitizer mode. `HOGAN_SHELL=1 scripts/docker-test.sh` opens a shell in the build container instead of running the suite.

Additional checks:

```sh
scripts/docker-test-tags.sh
scripts/docker-test-generations.sh
HOGAN_GEN_ASAN=1 scripts/docker-test-generations.sh
scripts/docker-test-generation-mutants.sh
scripts/docker-vary-test.sh
scripts/docker-test-cleanup-verifier.sh
scripts/docker-layout.sh
```

Run the main debug suite before the mutation checks, which reuse its build. The layout check needs the non-ASan Vinyl build and verifies allocator classes. See [fault injection](testing.md) for debug options and WAL error tests.

The [walker test modes](testing.md#walker-tests) exercise cleanup under different defaults, including model and mutation checks. The verifier suite also checks databases after walker cleanup; HTTP-ledger tests pass their configured `walk=` mode to the audit.

For a short mixed read, insert and tag-purge exercise after a production build:

```sh
HOGAN_LIB=/hogan/.work/hogan-production/libhogan.so \
HOGAN_VMOD_DIR=/hogan/.work/hogan-production \
    scripts/docker-mixed-load.sh 256M 100000 30 5 hogan
```

The arguments are RAM size, prefilled objects, duration in seconds, requested purges per second and mode. For historical comparability, `hogan` mode explicitly uses `walk=off` unless the RAM argument includes `walk=`, for example `256M,walk=kill`. The script otherwise defaults to the debug library at `/hogan/libhogan.so`. A short local run checks behaviour; use the [additional test tools](../qualification/README.md) for gzip, pressure and recovery checks.

For a fetch-start comparison, set `HOGAN_LOAD_MISS_READS=1` so each reader requests a fresh URL, and `HOGAN_LOAD_WRITERS=0` to remove the separate insertion stream. `HOGAN_LOAD_READERS` defaults to 12 and `HOGAN_LOAD_WRITERS` to 2. With `hogan` mode, `HOGAN_LOAD_PURGE_TAG_PREFIX=unused-` makes each purge use a distinct unrelated tag instead of `site`. Reader traffic is closed-loop: a faster cache receives more requests, so compare throughput as well as latency and actual purge completion rate.

## Install and load

The Makefile’s `install` target installs the extension under `PREFIX/lib` and the VMOD under `VMODDIR`, which defaults to `PREFIX/lib/vinyl/vmods`. Run it inside the prepared build environment, using the same source, build and RocksDB directories as the build. For example, to stage the production libraries under `.work/package/`:

```sh
HOGAN_SHELL=1 scripts/docker-test.sh
```

Then, in that container:

```sh
ROCKSDB=$(sh scripts/build-rocksdb.sh)
make VINYLSRC=/hogan/.work/vinyl-src \
    VINYLBUILD=/hogan/.work/vinyl-build \
    ROCKSDB="$ROCKSDB" O=/hogan/.work/hogan-production HOGAN_DEBUG=0 \
    PREFIX=/opt/hogan VMODDIR=/opt/hogan/lib \
    DESTDIR=/hogan/.work/package install
```

The staged files are `.work/package/opt/hogan/lib/libhogan.so` and `.work/package/opt/hogan/lib/libvmod_hogan.so`. This layout matches the launch and import paths in the [README examples](../README.md#run).

The extension contains RocksDB but dynamically links Snappy and the C++ runtime. Its runtime libraries include `libsnappy.so.1`, `libstdc++.so.6`, `libgcc_s.so.1`, `libm.so.6` and `libc.so.6`. On Debian and Ubuntu, Snappy and the C++ runtime come from `libsnappy1v5` and `libstdc++6`.

## The bundled RocksDB

Hogan does not use a system RocksDB. `rocksdb.pin` records the version, upstream commit, tarball URL and SHA-256. `scripts/build-rocksdb.sh` downloads the tarball if needed, verifies its checksum and caches the build under `.work/rocksdb/`. A first build previously took four to five minutes on eight to ten cores.

RocksDB is linked statically into `libhogan.so`, with its symbols hidden. This avoids collisions with other RocksDB users in a process where Vinyl loads extensions globally, and allows Vinyl to relocate the extension without needing a shared RocksDB beside it. The build disables assertions and SyncPoint hooks and enables the architecture’s CRC32C instructions. SST files use Snappy compression; blob bodies are not compressed by RocksDB.

`make` runs `scripts/check-build.sh` after linking. It checks the exported Hogan API, VMOD imports, absence of a shared RocksDB dependency, release-build settings and CRC instructions. Do not substitute a distribution archive for the pinned build.

For an offline build, put `rocksdb-<version>.tar.gz` in `.work/distfiles/` beforehand. Direct callers of `build-rocksdb.sh` can set `HOGAN_DISTFILES` and `HOGAN_ROCKSDB_CACHE`; the Docker test scripts do not forward those variables.

To upgrade RocksDB, update all four pin fields and rerun every test script. The new build gets a separate cache directory. Remove old cached builds only when no other work uses them.

Tools that open the database directly use `tools/librocksdb.so`, built from the same source and objects. Its parent directory is recorded in `.work/rocksdb/current`. The verifier requires that library through `HOGAN_ROCKSDB_LIB`; it never falls back to a system library. Do not load this diagnostic library into `vinyld`.

A distributed `libhogan.so` contains RocksDB and must include its licence notices. RocksDB offers Apache 2.0 or GPLv2 at the recipient’s choice; the build copies the upstream licence files into its output’s `licenses/` directory.
