#!/usr/bin/env bash
# Prints the runtime VCL for CONFIG. Everything except the tag imports, the
# purge call and Hogan's freshness checks is the same text for every
# configuration. The origin's xkey header stays on the stored object (xkey
# and Hogan both read it from there) and is removed only on delivery.
set -euo pipefail
: "${CONFIG:?malloc-xkey, fellow-xkey, hogan or malloc}"
: "${ORIGIN_PORT:?}"
imports= init= fetch= purge= hit= deliver= refresh= extra=
xkey_purge='        set req.http.X-Purged = xkey.purge(req.http.X-Purge-Tag);
        return (synth(200));'
case "$CONFIG" in
malloc-xkey)
    imports='import xkey from "/opt/xkey/libvmod_xkey.so";'
    purge="$xkey_purge"
    init='sub vcl_synth {
    if (req.http.X-Purged) { set resp.http.X-Purged = req.http.X-Purged; }
}'
    ;;
fellow-xkey)
    imports='import xkey from "/opt/xkey/libvmod_xkey.so";
import slash from "/opt/fellow/libvmod_slash.so";'
    purge="$xkey_purge"
    # Read-only: Fellow's effective tuning, for the record of what ran.
    extra='    if (req.url == "/__fellow_tuning") { return (synth(201)); }'
    init='sub vcl_synth {
    if (resp.status == 201) {
        set resp.status = 200;
        set resp.body = slash.get_tuning_json(storage.fellow);
        return (deliver);
    }
    if (req.http.X-Purged) { set resp.http.X-Purged = req.http.X-Purged; }
}'
    ;;
hogan)
    imports="import hogan from \"${HOGAN_DIR:-/opt/hogan-static}/libvmod_hogan.so\";"
    fetch='    hogan.begin_fetch("hogan");'
    purge='        if (!hogan.invalidate("hogan", req.http.X-Purge-Tag)) { return (synth(503)); }
        return (synth(200));'
    # As docs/disk-tags.md asks: a request on its last restart (4 is the
    # default max_restarts) is passed, so purges that keep rejecting its
    # fetches cannot turn it into a 503.
    extra='    if (req.restarts == 4) { return (pass); }'
    if [[ "${FRESHNESS_CHECK:-1}" == 1 ]]; then
        hit='    if (hogan.stale()) { return (restart); }'
        deliver="$hit"
        refresh='    if (hogan.stale()) { return (retry); }'
    fi
    ;;
malloc)
    # No tags, so a purge is refused rather than faked.
    purge="        return (synth(501));"
    ;;
*) echo "unknown CONFIG $CONFIG" >&2; exit 2 ;;
esac
cat <<EOF
vcl 4.1;
$imports
backend origin { .host = "127.0.0.1"; .port = "$ORIGIN_PORT"; }
sub vcl_recv {
    if (req.url == "/__ready") { return (synth(200)); }
    if (req.method == "PURGE") {
$purge
    }
$extra
}
sub vcl_backend_fetch {
$fetch
}
sub vcl_backend_response {
    # Only a 200 is stored. A refused fetch (500) cached for 24 h would put
    # back an objcore for a lost object and hide the loss from the
    # inventory check; abandoning it sends the client a 503 instead.
    if (beresp.status != 200) { return (abandon); }
    set beresp.ttl = 24h;
    set beresp.grace = 0s;
    set beresp.keep = 0s;
}
sub vcl_backend_refresh {
$refresh
}
sub vcl_hit {
$hit
}
sub vcl_deliver {
$deliver
    unset resp.http.xkey;
}
$init
EOF
