# Image for scripts/docker-test-packaged.sh: stock Debian with Vinyl Cache
# installed from the binary package repository, plus what it takes to compile
# hogan and the bundled RocksDB. vinyld, vinyltest and the VMODs the tests
# import come from the packages; nothing of Vinyl is compiled into the image.
#
# The second line of packages is for scripts/build-rocksdb.sh and the tests,
# the third and fourth are what Vinyl's configure asks for: hogan compiles
# against storage headers that no package installs, so the script configures
# the matching source tree to get them.
FROM debian:13

LABEL ai.ephemeral=true

ARG VINYL_RELEASE
ARG VCACHE_URL=https://packages.boffinate.com/vinyl-cache
ARG VCACHE_FINGERPRINT=AED8146A22F2973E48AE6A1118361320BD4BACCD

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates curl gnupg \
      g++ libsnappy-dev liburing-dev make patch procps python3 \
      libedit-dev libjemalloc-dev libncurses-dev libpcre2-dev libssl-dev \
      libunwind-dev pkgconf python3-docutils python3-sphinx \
 && rm -rf /var/lib/apt/lists/*

# The steps of the repository's own installation guide, for a fixed release.
RUN set -eu; \
    target=debian-13-$(dpkg --print-architecture); \
    install -d -m 0755 /etc/apt/keyrings; \
    curl -fsS "$VCACHE_URL/vcache-archive-keyring.asc" \
        -o /tmp/vcache-archive-keyring.asc; \
    test "$(gpg --show-keys --with-colons /tmp/vcache-archive-keyring.asc | \
        awk -F: '$1 == "fpr" {print $10; exit}')" = "$VCACHE_FINGERPRINT"; \
    install -m 0644 /tmp/vcache-archive-keyring.asc \
        /etc/apt/keyrings/vcache-archive-keyring.asc; \
    curl -fsS \
        "$VCACHE_URL/apt/vinyl/$target/releases/$VINYL_RELEASE/vcache-vinyl.sources" \
        -o /etc/apt/sources.list.d/vcache.sources; \
    apt-get update; \
    apt-get install -y --no-install-recommends vinyl-cache vinyl-cache-dev; \
    rm -rf /var/lib/apt/lists/* /tmp/vcache-archive-keyring.asc
