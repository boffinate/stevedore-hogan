# Tag recovery and production rollout

A tagged cache can miss purges while it is stopped, or hit a RocksDB write error where Hogan cannot tell if a purge committed. This runbook explains how to prevent stale content in production using `readiness=required`, external purge replay, and automatic child replacement.

Use this guide whenever your application relies on [Tag invalidation](disk-tags.md) for freshness.

## Caller and outbox responsibilities

Hogan only knows about purges that reach it. Your application or purge controller must:

- Record invalidation intent durably alongside origin data changes (for example, in a transactional outbox).
- Deliver each purge to every serving cache node and retry until acknowledged (duplicate purges are safe).
- Coordinate each restarting node independently.
- Ensure any authoritative bypass reaches a current origin (not a stale intermediate cache or lagging replica), or return an explicit error if the origin is unavailable.

## Startup quarantine and replay (`readiness=required`)

In production, enable startup quarantine on your tagged store:

```sh
-s hogan=hogan,/var/lib/hogan,2G,tags=X-Cache-Tags,readiness=required
```

Each new Vinyl child generates a unique 128-bit **incarnation** ID and starts quarantined (`g_tag_startup_unready=1`):

- `hogan.ready("hogan")` returns `false`.
- Cached deliveries, fetch reservations, and reusable tagged saves are blocked.
- `hogan.invalidate()` **still works**, so your controller can replay missed purges before opening traffic.

```mermaid
sequenceDiagram
    participant Controller
    participant Vinyl as Vinyl child (quarantined)
    participant Outbox as Purge outbox

    Note over Vinyl: Starts with new 128-bit incarnation ID (ready = false)
    Controller->>Vinyl: 1. Load probe VCL (logs hogan.incarnation)
    Vinyl-->>Controller: Returns literal incarnation ID
    Controller->>Outbox: 2. Read missed purges (skip if g_unclean_wipe=1)
    Controller->>Vinyl: Replay PURGE requests via hogan.invalidate()
    Vinyl-->>Controller: 200 OK for each purge
    Controller->>Vinyl: 3. Load control VCL calling hogan.reconcile("hogan", "<literal>")
    Vinyl-->>Controller: Quarantine cleared (ready = true)
    Controller->>Vinyl: 4. Verify hogan.ready("hogan") == true, switch to serving VCL
    Note over Controller: Return node to load balancer
```

### Controller handoff steps

1. **Read the child's incarnation ID:** Keep the node out of traffic. Load a read-only probe VCL whose `vcl_init` logs `hogan.incarnation("hogan")` to VSL, and capture that literal string:

   ```vcl
   import hogan from "/opt/hogan/lib/libvmod_hogan.so";
   import std;

   sub vcl_init {
       std.log("hogan_incarnation=" + hogan.incarnation("hogan"));
   }
   ```

2. **Replay missed purges (or confirm an empty start):**
   - If the store restored from a clean stop (`g_unclean_wipe=0`), replay all purges needed to cover retained objects. Any new origin mutations during replay must either join the replay stream or follow via normal acknowledged purges.
   - If the store started empty after an unclean stop (`g_unclean_wipe=1`), there are no old objects to replay against, so you can skip straight to step 3 (keep recording live mutations in your outbox).

3. **Reconcile this exact child:** Generate and load a short-lived control VCL with the captured literal incarnation ID:

   ```vcl
   import hogan from "/opt/hogan/lib/libvmod_hogan.so";

   sub vcl_init {
       if (!hogan.reconcile("hogan", "0123456789abcdef0123456789abcdef")) {
           return (fail);
       }
   }
   ```

   > **Warning:** Never write `hogan.reconcile("hogan", hogan.incarnation("hogan"))` in one VCL. Vinyl reruns `vcl_init` on every replacement child, which would automatically trust a restarted child without replaying missed purges.

4. **Activate serving VCL and admit traffic:** Confirm `hogan.ready("hogan")` is `true` for that incarnation, activate your serving VCL, discard obsolete control VCLs, and add the node back to rotation.

### Serving VCL guards for `readiness=required`

Place your authenticated purge route **before** the `hogan.ready()` check so replay still works during quarantine. Check `hogan.ready()` in both `vcl_recv` and `vcl_deliver` (a receive-time check cannot catch a request already in flight when a store becomes unready):

```vcl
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
    if (!hogan.ready("hogan")) {
        # Choose an explicit 503 or a tested authoritative-origin pass.
        return (synth(503, "Cache not ready"));
    }
    if (req.restarts >= 4) {
        return (pass);
    }
}

sub vcl_deliver {
    if (hogan.stale() || !hogan.ready("hogan")) {
        return (restart);
    }
    if (hogan.stopping("hogan")) {
        set resp.http.Connection = "close";
    }
}
```

Restrict Vinyl CLI and VCL-load access separately from HTTP purge callers. Never allow ordinary clients to assert readiness or bypass freshness checks via request headers.

## Recovering from a purge write error

If RocksDB returns an error during `hogan.invalidate()`, the batch might still have committed. Rather than risking stale reads, Hogan:

1. Sets `g_tag_uncertain=1`, blocks cached service, and keeps `hogan.open` on disk.
2. Logs the error and exits the cache child with a non-zero status.
3. Lets Vinyl's manager automatically start a replacement child (`auto_restart=on` by default). Every Hogan store in that child starts empty (`g_unclean_wipe=1`), and in-flight connections may drop (including the failing purge).

What to do when this happens:

1. **Retry unacknowledged purges:** Keep retrying any purge that returned `false` or lost its connection.
2. **Verify replacement:** Check the child error log, Vinyl's `MGT.child_stop` / `MGT.child_start` counters (the exiting child's `g_tag_uncertain` gauge disappears quickly), and `g_unclean_wipe=1` on the new child.
3. **Reconcile if `readiness=required`:** With `readiness=legacy`, the empty replacement refills and serves automatically. With `readiness=required`, the empty replacement stays quarantined until your controller completes steps 1, 3, and 4 above.
4. **Check underlying storage:** If the storage fault persists, the replacement child may fail repeatedly (Vinyl's manager does not back off). Remove the node from rotation and repair the disk or filesystem before returning it.

Note that this handles returned RocksDB write errors, not an indefinitely hung storage device (Hogan does not install a separate I/O watchdog).

## Operational checklist

Watch these signals in [Monitoring](monitoring.md):

- **Unexpected child exits or `g_tag_uncertain > 0`:** Investigate storage errors, retry unacknowledged purges, and reconcile `readiness=required` replacements.
- **`c_tag_purge_fail` or `c_tag_purge_refused` increasing:** That node missed a purge; keep retrying from your outbox.
- **`c_persist_fail`, `c_write_fail`, or sustained `g_write_failing`:** Storage write outage; inspect RocksDB `LOG` and disk health.
- **`g_unclean=1`:** Next restart will empty the store; plan for origin refill.
- **`c_tag_gen_read_fail > 0` or falling `c_tag_filter_skip` ratio:** Investigate `tag_gen` errors or raise `tag_filter=`.
- **Log line `hogan: opening the store took ...`:** Startup exceeded half of `startup_timeout`; raise `startup_timeout` before the store grows (see [Sizing startup_timeout](persistence.md#restart-and-sizing-startup_timeout)).

## Upgrades and rollbacks

- Pin Hogan, `libvmod_hogan.so`, Vinyl, RocksDB, and your VCL together.
- Follow [Stopping a cache that is in use](persistence.md#stopping-a-cache-that-is-in-use) for planned restarts.
- Never restore an older database snapshot from before a purge without replaying every purge sent since that snapshot, or start from an empty database directory instead.
- Check [Format compatibility](persistence.md#format-compatibility-and-multiple-stores) before reusing a database directory across builds.
