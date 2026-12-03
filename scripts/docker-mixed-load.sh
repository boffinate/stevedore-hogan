#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
#
# Mixed read/insert/purge load against vinyld with hogan, outside vtest, in
# the hogan-build image. Prints counters every second and a summary; exits
# non-zero if any client response was wrong or cut short.
#
#   scripts/docker-mixed-load.sh RAM OBJECTS SECONDS PURGES_PER_SECOND MODE
#
# MODE is "ban" (a ban of every object through the lurker), "cachetag" (a
# cachetag hard purge of a tag every object carries) or "none". Readers walk
# the objects in order, like the cachetag benchmark driver. Run
# scripts/docker-test.sh first: this reuses its Vinyl build and libhogan.so.
# "cachetag" needs HOGAN_CACHETAG_SRC, a libvmod-cachetag checkout, which is
# copied and built under .work/cachetag-src. HOGAN_LIB overrides the library.
# RAM is pasted into -shogan=hogan,<dir>,RAM, so hogan options can follow it
# ("256M,memtable=16M"). MALLOC_ARENA_MAX is passed through when set.
# HOGAN_STORAGE=malloc runs the same load on Vinyl's malloc storage with the
# same size, as a baseline for memory and throughput.
#
# The cachetag benchmark's concurrent-phase failure at 256 MB reproduces
# with: scripts/docker-mixed-load.sh 256M 100000 15 1 cachetag

set -eu

[ $# -eq 5 ] || { sed -n '4,20p' "$0"; exit 2; }
HERE=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${HOGAN_IMAGE:-hogan-build:latest}
LIB=${HOGAN_LIB:-/hogan/libhogan.so}
MOUNT_CT=
if [ "$5" = cachetag ]; then
	: "${HOGAN_CACHETAG_SRC:?set HOGAN_CACHETAG_SRC to a libvmod-cachetag checkout}"
	MOUNT_CT="-v $(cd "$HOGAN_CACHETAG_SRC" && pwd):/cachetag-src:ro"
fi

# shellcheck disable=SC2086
exec docker run --rm --label ai.ephemeral=true -v "$HERE:/hogan" $MOUNT_CT \
    -e RAM="$1" -e OBJECTS="$2" -e SECS="$3" -e RATE="$4" -e MODE="$5" \
    -e LIB="$LIB" -e STORAGE="${HOGAN_STORAGE:-hogan}" ${MALLOC_ARENA_MAX:+-e MALLOC_ARENA_MAX=$MALLOC_ARENA_MAX} \
    "$IMAGE" sh -eu -c '
PFX=/hogan/.work/vinyl-prefix
export PATH=$PFX/sbin:$PFX/bin:$PATH
test -x $PFX/sbin/vinyld || { echo "run scripts/docker-test.sh first" >&2; exit 2; }
D=$(mktemp -d)
VMODS=

if [ "$MODE" = cachetag ]; then
	CT=/hogan/.work/cachetag-src
	if [ ! -f $CT/src/.libs/libvmod_cachetag.so ]; then
		rm -rf $CT && mkdir -p $CT
		(cd /cachetag-src && tar --exclude=.git --exclude=benchmarks --exclude=patches \
		    --exclude=tests -cf - .) | tar -C $CT -xf -
		(cd $CT && PKG_CONFIG_PATH=$PFX/lib/pkgconfig CFLAGS="-O2 -g" \
		    ./bootstrap --prefix=$PFX && make -j"$(nproc)") \
		    > /hogan/.work/cachetag-build.log 2>&1 ||
		    { echo "cachetag build failed, see .work/cachetag-build.log" >&2; exit 1; }
	fi
	VMODS="-pvmod_path=$CT/src/.libs"
fi

python3 -c "import sys; sys.stdout.buffer.write(b\"01234567\" * 512)" > $D/body.bin
python3 -I /hogan/tests/hogan_backend.py $D/origin.port $D/body.bin keepalive &
BP=$!
while [ ! -f $D/origin.port ]; do sleep 0.1; done

{
	echo "vcl 4.1;"
	[ "$MODE" = cachetag ] && echo "import cachetag;"
	echo "backend origin { .host = \"127.0.0.1\"; .port = \"$(cat $D/origin.port)\"; }"
	case $MODE in
	cachetag) cat <<-EOV
		sub vcl_init { new tags = cachetag.namespace("bench"); }
		sub vcl_recv {
			if (req.method == "PURGE") {
				set req.http.purged = tags.purge(req.http.Key, mode = hard);
				return (synth(200));
			}
		}
		sub vcl_backend_response {
			set beresp.ttl = 1h;
			set beresp.grace = 0s;
			set beresp.keep = 0s;
			tags.add_header(bereq.http.X-Cache-Tags, sep = " ");
		}
		sub vcl_hit { if (tags.stale()) { return (restart); } }
		sub vcl_deliver { if (tags.stale()) { return (restart); } }
	EOV
	;;
	*) cat <<-EOV
		sub vcl_recv {
			if (req.method == "BAN") {
				ban("obj.http.X-Site == site");
				return (synth(200));
			}
		}
		sub vcl_backend_response {
			set beresp.ttl = 1h;
			set beresp.http.X-Site = "site";
		}
	EOV
	;;
	esac
} > $D/load.vcl

if [ "$STORAGE" = malloc ]; then
	SARGS="-smalloc,$RAM"
else
	SARGS="-E$LIB -shogan=hogan,$D/hogan.db,$RAM"
fi
# shellcheck disable=SC2086
vinyld -jnone -n $D/n -a 127.0.0.1:8080 -f $D/load.vcl $VMODS $SARGS \
    -pthread_pools=2 -pthread_pool_max=500 \
    -pban_lurker_age=0 -pban_lurker_batch=1000000 -pban_lurker_sleep=0.001
sleep 2
printf "idle rss_kb=%s\n" "$(awk "/VmRSS/{print \$2}" /proc/$(pgrep cache-main)/status)"

TAGS=0
[ "$MODE" = cachetag ] && TAGS=1
[ "$MODE" = none ] && RATE=0
set +e
HOGAN_LOAD_SEQUENTIAL=1 HOGAN_LOAD_TAGS=$TAGS python3 -I \
    /hogan/tests/hogan_load.py 127.0.0.1 8080 $D/body.bin \
    $OBJECTS 12 2 $SECS $RATE all &
LP=$!
F="-f MAIN.fetch_failed -f MAIN.n_lru_nuked -f MAIN.n_object -f MAIN.exp_mailed -f MAIN.exp_received -f HOGAN.hogan.c_fail -f HOGAN.hogan.c_reload -f HOGAN.hogan.g_resident -f HOGAN.hogan.g_queue_items -f HOGAN.hogan.g_queue_bytes -f SMA.s0.g_bytes"
while kill -0 $LP 2>/dev/null; do
	sleep 1
	printf "rss_kb=%s " "$(awk "/VmRSS/{print \$2}" /proc/$(pgrep cache-main)/status)"
	vinylstat -n $D/n -1 $F | awk "{printf \"%s=%s \", \$1, \$2} END {print \"\"}"
done
wait $LP
RC=$?
vinylstat -n $D/n -1 -f "HOGAN.*" -f "MAIN.n_lru*" -f "MAIN.fetch_*" \
    -f MAIN.n_object -f "MAIN.bans_*killed" -f "CACHETAG.*.sweep_killed" |
    awk "\$2 != 0"
pkill vinyld
kill $BP
exit $RC
'
