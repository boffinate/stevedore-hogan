#!/bin/sh
# Called by scripts/docker-test-packaged.sh inside its container, as root.
#
#   packaged-jail-restart.sh <directory holding libhogan.so and libvmod_hogan.so>
#
# Uses the selected SDK and the normal Unix jail, so the cache worker runs
# as HOGAN_JAIL_USER (default: the engine name). VTCs disable the jail and
# cannot exercise the store directory permissions required by a service.
#
# Fills a tagged store through the documented VCL, stops with SIGTERM,
# starts again with the origin gone, and expects every object back from the
# store.

set -eu

HOGAN_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
. "$HOGAN_DIR/scripts/vcache-env.sh"
HOGAN_JAIL_USER=${HOGAN_JAIL_USER:-$HOGAN_ENGINE}
OUT=$1
OBJECTS=40
CACHE=127.0.0.1:18080
ORIGIN_PORT=18081
STORE=/var/lib/hogan-jail-restart

T=$(mktemp -d /tmp/hogan-jail.XXXXXX)
# The cache process must reach its working directory below this one.
chmod 755 "$T"
ORIGIN=
MGT=

cleanup() {
	[ -z "$MGT" ] || kill "$MGT" 2>/dev/null || true
	[ -z "$ORIGIN" ] || kill "$ORIGIN" 2>/dev/null || true
}
trap cleanup EXIT

fail() {
	echo "packaged jail restart: $*" >&2
	echo "--- vinyld output" >&2
	cat "$T/vinyld.log" >&2 || true
	exit 1
}

cat > "$T/origin.py" <<'EOF'
import http.server
import sys


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        body = (self.path.encode() + b"\n") * 2000
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "max-age=3600")
        self.send_header("X-Cache-Tags", "site")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), Handler).serve_forever()
EOF

cat > "$T/jail.vcl" <<EOF
vcl 4.1;

import hogan from "$OUT/libvmod_hogan.so";

backend origin { .host = "127.0.0.1"; .port = "$ORIGIN_PORT"; }

sub vcl_backend_fetch { hogan.begin_fetch("hogan"); }
sub vcl_hit { if (hogan.stale()) { return (restart); } }
sub vcl_deliver { if (hogan.stale()) { return (restart); } }
sub vcl_backend_refresh { if (hogan.stale()) { return (retry); } }
EOF

start() {
	"$VCACHE_DAEMON" -F -n "$T/n" -a "$CACHE" -f "$T/jail.vcl" \
	    -E "$OUT/libhogan.so" \
	    -s "hogan=hogan,$STORE,64M,tags=X-Cache-Tags" \
	    >> "$T/vinyld.log" 2>&1 &
	MGT=$!
	i=0
	# 000 is curl's code for a refused connection: the port is bound
	# but not listening until the store is restored. The URL is one of
	# the objects, so that the probe adds nothing to the store.
	while [ "$(curl -s -o /dev/null -w '%{http_code}' "http://$CACHE/o0")" = 000 ]; do
		i=$((i + 1))
		[ "$i" -lt 300 ] || fail "vinyld did not accept connections"
		kill -0 "$MGT" 2>/dev/null || fail "vinyld exited"
		sleep 0.1
	done
}

stop() {
	kill -TERM "$MGT"
	wait "$MGT" || true
	MGT=
}

counter() {
	"$VCACHE_STAT" -n "$T/n" -1 -f "HOGAN.hogan.$1" | awk '{ print $2 }'
}

expect_counter() {
	i=0
	while [ "$(counter "$1")" != "$2" ]; do
		i=$((i + 1))
		[ "$i" -lt 100 ] || fail "$1 is $(counter "$1"), expected $2"
		sleep 0.1
	done
}

# Every object, with the size its URL gives it.
fetch_all() {
	n=0
	while [ "$n" -lt "$OBJECTS" ]; do
		path=/o$n
		code=$(curl -s -o "$T/body" -w '%{http_code}' "http://$CACHE$path")
		[ "$code" = 200 ] || fail "$1: $path answered $code"
		size=$(wc -c < "$T/body")
		[ "$size" -eq $(((${#path} + 1) * 2000)) ] ||
		    fail "$1: $path has $size bytes"
		n=$((n + 1))
	done
}

# As docs/building.md tells an administrator to.
rm -rf "$STORE"
install -d -o "$HOGAN_JAIL_USER" -g "$(id -gn "$HOGAN_JAIL_USER")" "$STORE"

python3 "$T/origin.py" "$ORIGIN_PORT" &
ORIGIN=$!

start
child_user=$(ps -o user= --ppid "$MGT" | sort -u | tr '\n' ' ')
[ "$child_user" = "$HOGAN_JAIL_USER " ] ||
    fail "the cache process runs as '$child_user', not as $HOGAN_JAIL_USER"
fetch_all fill
expect_counter c_persist "$OBJECTS"
expect_counter g_queue_items 0
stop

kill "$ORIGIN"
wait "$ORIGIN" 2>/dev/null || true
ORIGIN=

start
expect_counter c_restored "$OBJECTS"
fetch_all "after the restart, origin gone"
stop

echo "=== packaged jail restart: ok, cache process ran as $HOGAN_JAIL_USER, $OBJECTS of $OBJECTS objects served from the store after a restart"
