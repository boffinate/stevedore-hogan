# Build and test image for hogan: Vinyl's Ubuntu build image plus RocksDB.
FROM vinyl-cache-ubuntu-build:latest

LABEL ai.ephemeral=true

RUN apt-get update \
 && apt-get install -y --no-install-recommends librocksdb-dev liburing-dev patch \
 && rm -rf /var/lib/apt/lists/* \
 && dpkg-query -W librocksdb-dev liburing-dev patch > /etc/hogan-build-packages
