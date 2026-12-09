# Build and test image for hogan: Vinyl's Ubuntu build image plus what
# scripts/build-rocksdb.sh needs to fetch and compile the bundled RocksDB.
# libsnappy-dev is the one compression library RocksDB is built with;
# libhogan.so links libsnappy dynamically, so an image that only runs hogan
# needs libsnappy1v5 and libstdc++6.
FROM vinyl-cache-ubuntu-build:latest

LABEL ai.ephemeral=true

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates curl g++ libsnappy-dev liburing-dev patch \
 && rm -rf /var/lib/apt/lists/* \
 && dpkg-query -W ca-certificates curl g++ libsnappy-dev liburing-dev patch \
      > /etc/hogan-build-packages
