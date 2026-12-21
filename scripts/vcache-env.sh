#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Source after selecting the engine's PKG_CONFIG_PATH. Standalone tool names
# remain flavor-specific even though both SDKs provide the VCache interface.

HOGAN_ENGINE=${HOGAN_ENGINE:-vinyl}
case "$HOGAN_ENGINE" in
	vinyl) VCACHE_HEADER=X-Vinyl ;;
	varnish) VCACHE_HEADER=X-Varnish ;;
	*) echo "unsupported HOGAN_ENGINE: $HOGAN_ENGINE (expected vinyl or varnish)" >&2; exit 2 ;;
esac
VCACHE_API=${HOGAN_ENGINE}api
VCACHE_BINDIR=$(pkg-config --variable=bindir "$VCACHE_API")
VCACHE_SBINDIR=$(pkg-config --variable=sbindir "$VCACHE_API")
VCACHE_LIBDIR=$(pkg-config --variable=libdir "$VCACHE_API")
VCACHE_TESTEXT=${HOGAN_VTESTEXT:-$(pkg-config --variable=vtestext "$VCACHE_API")}
VCACHE_VMODTOOL=$(pkg-config --variable=vmodtool "$VCACHE_API")
VCACHE_VSCTOOL=$(pkg-config --variable=vsctool "$VCACHE_API")
VCACHE_CFLAGS=$(pkg-config --cflags "$VCACHE_API")
VCACHE_DAEMON=$VCACHE_SBINDIR/${HOGAN_ENGINE}d
VCACHE_STAT=$VCACHE_BINDIR/${HOGAN_ENGINE}stat
VCACHE_ADM=$VCACHE_BINDIR/${HOGAN_ENGINE}adm
VCACHE_LOG=$VCACHE_BINDIR/${HOGAN_ENGINE}log
for VCACHE_TOOL in "$VCACHE_DAEMON" "$VCACHE_BINDIR/vtest" "$VCACHE_STAT" "$VCACHE_ADM" "$VCACHE_LOG"; do
	if [ ! -x "$VCACHE_TOOL" ]; then
		echo "incomplete $VCACHE_API SDK: missing executable $VCACHE_TOOL" >&2
		exit 2
	fi
done
for VCACHE_FILE in "$VCACHE_TESTEXT" "$VCACHE_VMODTOOL" "$VCACHE_VSCTOOL"; do
	if [ ! -f "$VCACHE_FILE" ]; then
		echo "incomplete $VCACHE_API SDK: missing file $VCACHE_FILE" >&2
		exit 2
	fi
done
export PATH="$VCACHE_SBINDIR:$VCACHE_BINDIR:$PATH"
export LD_LIBRARY_PATH="$VCACHE_LIBDIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export HOGAN_ENGINE
export VCACHE_API VCACHE_BINDIR VCACHE_SBINDIR VCACHE_LIBDIR VCACHE_TESTEXT
export VCACHE_VMODTOOL VCACHE_VSCTOOL VCACHE_CFLAGS
export VCACHE_DAEMON VCACHE_STAT VCACHE_ADM VCACHE_LOG VCACHE_HEADER
export HOGAN_VCACHE_STAT="$VCACHE_STAT" HOGAN_VCACHE_HEADER="$VCACHE_HEADER"
