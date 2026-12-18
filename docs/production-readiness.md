# Deployment and recovery

A tagged cache can miss invalidations while it is stopped. It can also encounter a write error without knowing whether the purge reached disk. This guide explains how to keep that cache out of service until it is safe to reuse its saved objects.

Use it when an application relies on [tag invalidation](disk-tags.md) for freshness. Hogan provides purge acknowledgements and a local readiness check. Acknowledged history reaches disk at a flush or clean stop; any other stop makes the next start empty the store. Your application or controller must retain invalidations, deliver them to every serving node and coordinate recovery with origin changes.

Tags are extensively tested and disabled by default; see the [requirements for enabling tags](disk-tags.md#requirements-for-enabling-tags). Validate freshness, recovery, capacity and latency with your application and storage settings before deployment. Regression tests do not establish a production capacity or latency guarantee.

## Freshness and caller responsibilities

After a successful matching purge, every later final `hogan.stale()` decision rejects an older matching object. A response whose final decision preceded acknowledgement can finish afterward. Origin-commit time and client-receipt time do not define this boundary.

Use `begin_fetch()` before origin access and the checks in both `vcl_hit` and `vcl_deliver`, including grace and error paths, plus `vcl_backend_refresh` and `hogan.stopping("hogan")` as shown in [vcl/hogan_tags.vcl](../vcl/hogan_tags.vcl) and [the complete example](disk-tags.md#configure-tags). Pass a request on its last restart (`req.restarts >= 4` for the default `max_restarts`), or frequent purges of its tags can end it with a 503. Preserve the configured origin tag header (never move a 304 replacement outside Hogan while stripping its tag header). Treat failed invalidations as failures, retaining them for retry or reconciliation.

An origin change without a delivered invalidation is invisible to Hogan. Keep invalidation intent durably with the origin mutation, for example in a transactional outbox. Retry until every serving target acknowledges or is removed from service. Duplicate delivery is safe. Multi-node service requires a separate replay and readiness decision for each returning child.

Authoritative bypass must reach a current origin, without a stale intermediate cache or lagging replica. If that origin is unavailable, return an explicit failure. Test the routing and origin-error policy for your application.

## Startup and replay

Enable startup quarantine on the tagged store:

```sh
-s hogan=hogan,/var/lib/hogan,512M,tags=X-Cache-Tags,readiness=required
```

This is a readiness example, not a complete capacity configuration. See [memory sizing](memory.md) and [storage limits](storage-limits.md).

Each new Vinyl child gets a unique 128-bit *incarnation*, identifying that particular child process, and starts with `g_tag_startup_unready=1`. Cached delivery, fetch reservations and reusable publication remain blocked. Purges are still accepted so a controller can replay them before it reconciles the child.

A trusted controller must complete this sequence:

1. Keep the child out of cached service. Load a read-only probe VCL whose `vcl_init` logs `hogan.incarnation("hogan")` to the privileged VSL channel. Capture that literal value.
2. Replay the complete authoritative history needed to protect retained objects, or rebuild an empty store. Coordinate origin mutations across this handoff: each change must either join replay or follow it through normal acknowledged delivery.
3. Load a separate control VCL whose `vcl_init` calls `hogan.reconcile("hogan", "captured-literal")`. Supply the previously captured value, not a fresh function call.
4. Verify `hogan.ready("hogan")` for that same incarnation, select the reviewed serving VCL, and only then admit traffic. Remove obsolete inactive control VCLs.

Never retain a VCL that calls `reconcile(store, incarnation(store))`: Vinyl reruns `vcl_init` for every replacement child, which would automatically trust that child without replay. A retained literal cannot match the next child. A successful VCL load alone is also insufficient: a stale literal can be refused harmlessly while the child stays unready.

A healthy local purge history cannot prove the controller delivered every invalidation. Replaying only recent missed messages cannot recover an older generation lost through corruption. Full authoritative replay or an empty rebuild must cover the content you intend to retain.

After anything but a clean stop, Hogan does the empty rebuild itself: the child starts with an empty store and `g_unclean_wipe=1` (see [the marker](persistence.md#the-marker)). It holds nothing to replay against, so step 2 has no content to protect, though invalidations sent while it was down still belong in the controller's retained history. Keep steps 1, 3 and 4: readiness is still per child, and a controller should not admit traffic on the strength of a gauge it read from a different child.

## Serving VCL and access control

Handle the authenticated purge/replay route before the receive-time readiness guard, so it remains reachable during quarantine. Restrict CLI and VCL-load access separately from HTTP purge access. An ordinary client must never be able to assert readiness or bypass freshness checks through a request header.

Use `hogan.ready(store)` in `vcl_recv` to choose explicit failure or tested authoritative bypass when the store is unready. Also check it at the final decision for cache-derived responses that could have moved outside Hogan, alongside `hogan.stale()` for the selected object. A receive-time guard cannot stop a request already waiting for delivery. Ordinary objects outside Hogan return false from `stale()`, so that check alone cannot identify every earlier Hogan dependency.

The tested diagnostic VCL restarts when its final check sees unreadiness; its receive guard then returns 503. The regression fixtures are not an authenticated production purge API. Your deployment still needs its own authentication, durable delivery, mutation barrier and bypass tests.

## Planned stops and restarts

A stop keeps the store only if it ends cleanly, and it cannot end while clients keep sending on open connections. Take the child out of rotation first, let the VCL close the remaining connections with `hogan.stopping()`, then stop it, and check for the clean-stop line in the log: the steps are in [stopping a cache that is in use](persistence.md#stopping-a-cache-that-is-in-use).

A start restores the whole store before the child answers the manager, and Vinyl listens on the client ports only after that: connections are refused until the restore has ended, and every purge the child accepts reaches the restored objects. Health checks see the node as down meanwhile. Set `startup_timeout` (at least 600 seconds as a starting floor, with a matching higher systemd `TimeoutStartSec`) well above the longest restore you expect: a start that takes longer than the larger of `startup_timeout` and `cli_timeout` is killed, and the next start empties the store. Hogan logs a line asking for `startup_timeout` to be raised once a start has taken more than half of that limit. See [sizing the startup timeout](persistence.md#sizing-the-startup-timeout).

## Recovering from an uncertain write

A purge write error may mean the batch committed despite the reported failure. Hogan sets `g_tag_uncertain`, blocks cached service, and marks the stop unclean. It then exits the cache child with a nonzero status. Vinyl's existing manager automatically starts a replacement when `auto_restart` is on, its default. This needs no additional systemd service. The exit skips orderly shutdown, so every Hogan store in that child starts empty; other in-memory caches in the child are also lost. Requests and connections in flight can be interrupted, including the purge that caused the exit.

The replacement uses the same readiness setting. With the default `readiness=legacy`, it can refill from the current authoritative origin and serve new cache hits automatically. With `readiness=required`, it remains quarantined until the controller completes the incarnation-specific handoff above. Hogan does not silently reconcile a required-readiness store, even after an empty rebuild.

1. Retain and retry every purge without a successful acknowledgement, including connection failures during replacement. Starting empty prevents old cached objects from surviving missed purges; it does not replace the caller's invalidation delivery or the requirement for a current authoritative origin.
2. Check the child-exit log and the manager's `MGT.child_stop` and `MGT.child_start` counters. The old child's uncertainty gauge and purge counters may disappear before monitoring samples them. Verify `g_unclean_wipe=1` in the replacement.
3. For `readiness=required`, coordinate pending invalidations and origin mutations, complete the empty-store handoff, and verify readiness for that same replacement incarnation before returning it to cached service.
4. Verify a fresh origin fetch followed by cache hits. If storage remains unusable or the replacement cannot start, keep the node out of service and repair the fault. Use a healthy peer or authoritative bypass if the deployment provides one; otherwise expect a recovery outage.

If `auto_restart` is disabled, the child exits and stays stopped. An explicit manager stop also suppresses replacement. The manager does not back off repeated child exits, and a failed replacement startup can leave the child stopped; this mechanism cannot repair persistent storage faults. It handles a write call that returns an error, not one that remains blocked inside RocksDB. No additional I/O watchdog is installed.

## What to monitor and do

- A purge-history error in the child log, an unexpected child exit, or `g_tag_uncertain > 0`: retain invalidations and check replacement and readiness as above. A false `ready()` on a serving target still requires withdrawal or authoritative bypass.
- An increase in `c_tag_purge_fail` or `c_tag_purge_refused`: that target has not acknowledged the purge. Retain and replay it; distinguish known refusal from an ambiguous write.
- An increase in `c_persist_fail`, `c_write_fail`, or sustained `g_write_failing`: investigate storage and persistence. Record the fault; a lost write is not a normal capacity refusal.
- `g_unclean=1`: the next start empties the store. Plan for the origin refill. `g_unclean_wipe=1` after a start means it has happened.
- `c_tag_gen_read_fail > 0` or a sustained drop in `c_tag_filter_skip / c_tag_digests_checked`: investigate `tag_gen` storage errors or resize `tag_filter=` if distinct purge churn has saturated the filter. Compare externally recorded history with the store; high-water and entry-count gauges cannot detect every missing generation.
- Directory bytes plus `g_disk_reserve` approaching `disk=`, low filesystem space or save refusals: reduce pressure before history and recovery run out of room. Distinguish invalidated objects from reclaimed physical bytes.
- Loader completion or failure: `g_loaded=1` once the child answers; check logs, persistence failures and expected inventory before trusting the restored contents. The flag means the loader ended, not that it succeeded. `c_restore_skip` does not prove deletion committed.
- The log line `hogan: opening the store took ...`: the restore used more than half of the time the manager allows a start. Raise `startup_timeout` before the store grows further.

Object restoration always ends before the child serves. A controller that wants to trust the restored contents must also require a successful scan, no persistence failures and the expected inventory. A failed loader deletion may have committed despite its error; keep the child quarantined and recover on a healthy reopened or empty store.

See [monitoring](monitoring.md) and [stopped-store auditing](cleanup-verifier.md) for the signals and their limits. Forced compaction is not proof that recovery succeeded.

## Upgrades, rollback and rollout

Pin Hogan, its VMOD, Vinyl, RocksDB and the serving VCL together. Use one persistent Hogan store per child. Record storage options, tag limits, process-memory allowance, disk reserve and filesystem assumptions for your deployment. See [persistence](persistence.md).

For an upgrade, interrupted handoff, snapshot restore or rollback, preserve acknowledged invalidations or start empty and refill from the authoritative origin. Never serve a snapshot predating a purge without replay. Rehearse origin refill load, disk-space needs, node removal and bypass before rollout. See [format compatibility](storage-format.md#compatibility).

Process-crash tests do not establish physical power-loss behavior. Validate your filesystem and device assumptions separately.
