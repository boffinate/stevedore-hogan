# Tag recovery and production rollout

A tagged cache can miss purges while it is stopped, or hit a RocksDB write error where Hogan cannot tell if a purge committed. This runbook explains how to prevent stale content in production using `readiness=required`, external purge replay, native Vinyl monitoring, and deliberate recovery.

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

   > **Warning:** Never write `hogan.reconcile("hogan", hogan.incarnation("hogan"))` in one VCL. Vinyl reruns `vcl_init` on every child, which would trust a restarted child without replaying missed purges.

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
2. Logs the error, returns failure for that purge, and refuses later purges in the same child.
3. Keeps the child running. `reconcile()` does not clear uncertainty, and repairing the underlying fault does not unlock the live store.

What to do when this happens:

1. **Confirm and contain:** Query `vinylstat -n INSTANCE -1 -f 'HOGAN.*'` and confirm `g_tag_uncertain=1` for the affected store. `vinyladm -n INSTANCE status` only establishes child liveness; it does not establish that the store can safely serve. Withdraw traffic that depends on the store and retain every purge that returned `false` or lost its connection.
2. **Repair storage:** Preserve the Hogan and RocksDB logs, then address the storage fault. Do not use `reconcile()`, remove `hogan.open`, bypass the directory lock, or restore an older database snapshot to unlock a live uncertain store.
3. **Stop and start deliberately:** Use `vinyladm -n INSTANCE stop`, confirm the child is stopped with `vinyladm -n INSTANCE status`, then run `vinyladm -n INSTANCE start` for the same directory. The failed store starts empty (`g_unclean_wipe=1`). A forced kill or stop timeout can mark other open stores unclean, so inspect each store's own result. If startup fails or the fault returns, keep the node withdrawn and investigate instead of repeatedly restarting it.
4. **Recover service:** Retry retained purges as appropriate. With legacy readiness, confirm a fresh origin fetch and a subsequent hit before returning traffic. With `readiness=required`, keep traffic withdrawn, capture the new incarnation, perform the normal replay or empty-store handoff above, and reconcile the new literal incarnation. An old control VCL must not release the new child.
5. **Verify the new child:** Check `MGT.child_start`, current child identity, and `g_unclean_wipe`. A gauge clearing on its own can mean an ordinary crash caused a replacement; it does not prove an in-place recovery.

Ordinary crashes, OOM kills, and process restarts still use Vinyl's existing supervisor. They can replace a fenced child and empty the store, resetting per-child gauges. This policy handles returned RocksDB write errors, not an indefinitely hung storage device; Hogan does not install a separate I/O watchdog.

## Operational checklist

Watch these signals in [Monitoring](monitoring.md):

- **`g_tag_uncertain=1`:** Treat the affected store as unavailable, retain failed invalidations, investigate storage, and use the deliberate stop/start procedure. A missing field, failed collection, or stopped child is unhealthy or unknown, never a healthy zero.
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
