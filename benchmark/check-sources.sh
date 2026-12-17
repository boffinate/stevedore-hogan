#!/usr/bin/env bash
# Usage: benchmark/check-sources.sh <sources directory> [rocksdb.pin]
#
# Checks every tarball sources.lock names against its sha256, and that the
# RocksDB line agrees with a rocksdb.pin (default: this checkout's; the
# image build passes the one of the Hogan commit it builds). Prints one line
# per tarball and exits non-zero on the first problem.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
dir=${1:?sources directory}
pin=${2:-$here/../rocksdb.pin}
bad=0
while read -r name tarball sum version _; do
    [[ -z "$name" || "$name" == \#* || "$tarball" == - ]] && continue
    f=$dir/$tarball
    if [[ ! -f "$f" ]]; then
        echo "missing  $tarball" >&2; bad=1; continue
    fi
    got=$(sha256sum "$f" | cut -d' ' -f1)
    if [[ "$got" != "$sum" ]]; then
        echo "MISMATCH $tarball: $got, sources.lock says $sum" >&2; bad=1; continue
    fi
    echo "ok       $tarball $sum"
    if [[ "$name" == rocksdb ]]; then
        pv=$(sed -n 's/^ROCKSDB_VERSION=//p' "$pin"); ps=$(sed -n 's/^ROCKSDB_SHA256=//p' "$pin")
        if [[ "$pv" != "$version" || "$ps" != "$sum" ]]; then
            echo "MISMATCH rocksdb: rocksdb.pin says $pv $ps, sources.lock says $version $sum" >&2; bad=1
        fi
    fi
done < "$here/sources.lock"
exit $bad
