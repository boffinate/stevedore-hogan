# Canonical reference VCL for a tagged Hogan store named "hogan".
#
# Include this file after `vcl 4.1;`, `import hogan from "...";`, and your
# backend declarations, or merge its subroutines into your own VCL.
#
# Contract notes:
# - Store name: replace "hogan" if your `-s` store name differs.
# - Origin header: preserve the configured `tags=<header>` response header on
#   cached objects so Hogan can record and check its tags.
# - Final-restart pass guard: keep `req.restarts >= 4` aligned with
#   `max_restarts` (4 by default). Repeated purges that cross a fetch force
#   restarts; passing on the final attempt falls back to the origin instead of
#   returning 503.
# - 304 replacements (`3ea39da`): do NOT simultaneously store a 304 copy
#   outside Hogan (for example in Transient or malloc) AND strip its tag
#   header before publication. Either keep the replacement in Hogan or keep
#   its tag header intact.
# - Production recovery: for `readiness=required` stores, add `hogan.ready()`
#   guards and controller reconciliation as documented in
#   `docs/production-readiness.md`.

acl purge_clients {
	"127.0.0.1";
	"::1";
}

sub vcl_recv {
	if (req.method == "PURGE") {
		if (client.ip !~ purge_clients) {
			return (synth(403, "Purge forbidden"));
		}
		if (!hogan.invalidate("hogan", req.http.X-Purge-Tag)) {
			return (synth(503, "Tag purge did not complete"));
		}
		return (synth(200, "Tag purge complete"));
	}
	# Final-restart pass guard: 4 is the default max_restarts.
	if (req.restarts >= 4) {
		return (pass);
	}
}

sub vcl_backend_fetch {
	hogan.begin_fetch("hogan");
}

sub vcl_hit {
	if (hogan.stale()) {
		return (restart);
	}
}

sub vcl_deliver {
	if (hogan.stale()) {
		return (restart);
	}
	if (hogan.stopping("hogan")) {
		set resp.http.Connection = "close";
	}
}

sub vcl_synth {
	if (hogan.stopping("hogan")) {
		set resp.http.Connection = "close";
	}
}

sub vcl_backend_refresh {
	if (hogan.stale()) {
		return (retry);
	}
}
