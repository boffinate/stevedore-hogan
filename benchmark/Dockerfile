# The benchmark image: one image serves every configuration, the load
# container and the analysis. build-image.sh assembles the context: the
# third-party tarballs in sources/, Hogan's RocksDB recipe and Hogan itself
# from the commit being measured, and the harness files.
#
# Layers run from the slowest-changing input to the fastest, so that images of
# two Hogan commits share the Vinyl, Fellow, xkey and RocksDB layers. Nothing
# after the package layer has network access.
ARG BASE_IMAGE=vinyl-cache-ubuntu-build:latest
FROM ${BASE_IMAGE}
LABEL ai.ephemeral=true

# Installs only what the base lacks; /opt/build-packages.txt records exact
# versions. libhogan.so must not be able to fall back on a packaged RocksDB,
# so any is purged without autoremove.
RUN set -e; need=""; \
    for p in libsnappy-dev libsnappy1v5 g++ liburing-dev libxxhash-dev libncurses-dev patch golang-go linux-perf python3 procps; do \
        dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'install ok installed' || need="$need $p"; \
    done; \
    if [ -n "$need" ]; then apt-get update && apt-get install -y --no-install-recommends $need && rm -rf /var/lib/apt/lists/*; fi; \
    rocks=$( (dpkg-query -W -f='${binary:Package}\n' '*rocksdb*' 2>/dev/null || true) | tr '\n' ' '); \
    if [ -n "$rocks" ]; then apt-get purge -y $rocks; fi; \
    if dpkg -l | grep -i rocksdb; then echo "a RocksDB package is still installed" >&2; exit 1; fi; \
    dpkg-query -W libsnappy-dev libsnappy1v5 g++ liburing-dev libxxhash-dev golang-go linux-perf python3 gcc libjemalloc2 > /opt/build-packages.txt; \
    echo "purged: ${rocks:-none}" >> /opt/build-packages.txt

COPY sources/vinyl-*.tar.gz sources/slash-*.tar.gz sources/cachetag-*.tar.gz sources/varnish-modules-*.tar.gz /src/tarballs/
COPY harness/build-deps.sh /src/build-deps.sh
RUN --network=none bash /src/build-deps.sh > /opt/build-deps.log 2>&1 || { tail -80 /opt/build-deps.log; exit 1; }

# HOGAN_DISTFILES holds the pinned tarball, so build-rocksdb.sh downloads
# nothing; it would print "fetching" if it tried, and it checks the tarball
# against rocksdb.pin either way. RocksDB's own compile lines are in the
# build.log of the directory it prints.
COPY sources/rocksdb-*.tar.gz /src/distfiles/
COPY hogan-rocksdb/ /src/hogan-rocksdb/
RUN --network=none cd /src/hogan-rocksdb && \
    { HOGAN_DISTFILES=/src/distfiles HOGAN_ROCKSDB_CACHE=/opt/rocksdb sh scripts/build-rocksdb.sh > /opt/hogan-static.rocksdb 2> /opt/rocksdb-static.log || \
      { cat /opt/rocksdb-static.log; exit 1; }; } && \
    ! grep -q fetching /opt/rocksdb-static.log

ARG HOGAN_DEBUG=0
COPY hogan.tar harness/build-hogan.sh /src/
RUN --network=none HOGAN_DEBUG=$HOGAN_DEBUG bash /src/build-hogan.sh > /opt/build-hogan.log 2>&1 || { tail -80 /opt/build-hogan.log; exit 1; }

COPY harness/driver.go harness/go.mod /src/driver/
RUN --network=none cd /src/driver && CGO_ENABLED=0 GOFLAGS= GOPROXY=off GOTOOLCHAIN=local go build -trimpath -o /opt/bin/driver . && \
    go vet . && go version -m /opt/bin/driver > /opt/driver-version.txt
# A race-detector build for check runs only (run.py --race-driver).
RUN --network=none cd /src/driver && CGO_ENABLED=1 GOFLAGS= GOPROXY=off GOTOOLCHAIN=local go build -race -trimpath -o /opt/bin/driver-race .

COPY harness/cache-entry.sh harness/stamp.py harness/vcl.sh harness/run.py harness/analyze.py harness/host.sh harness/stop-cache.sh /opt/harness/
COPY build-info.txt /opt/build-info.txt
