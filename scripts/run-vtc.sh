#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
set -eu

HOGAN_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/vcache-env.sh"
exec "$VCACHE_BINDIR/vtest" -E "$VCACHE_TESTEXT" \
    -Dvcache_header="$VCACHE_HEADER" -Dvcache_daemon="$VCACHE_DAEMON" \
    -Dvcache_stat="$VCACHE_STAT" -Dvcache_adm="$VCACHE_ADM" \
    -Dvcache_log="$VCACHE_LOG" "$@"
