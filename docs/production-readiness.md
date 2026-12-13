# Deployment and recovery

A tagged cache can miss invalidations while it is stopped. It can also encounter a write error without knowing whether the purge reached disk. This guide explains how to keep that cache out of service until it is safe to reuse its saved objects.

Use it when an application relies on [tag invalidation](disk-tags.md) for freshness. Hogan provides durable purge acknowledgements and a local readiness check. Your application or controller must retain invalidations, deliver them to every serving node and coordinate recovery with origin changes.

A named single-store laboratory profile passed [qualification tests](qualification.md). That establishes the recorded component behaviour, not readiness of an arbitrary application deployment. Tags remain experimental outside that profile.

## Freshness and caller responsibilities

After a successful matching purge, every later final `hogan.stale()` decision rejects an older matching object. A response whose final decision preceded acknowledgement can finish afterward. Origin-commit time and client-receipt time do not define this boundary.

Use `begin_fetch()` before origin access and the checks in both `vcl_hit` and `vcl_deliver`, including grace and error paths. Preserve the configured origin tag header. Treat failed invalidations as failures, retaining them for retry or reconciliation.

An origin change without a delivered invalidation is invisible to Hogan. Keep invalidation intent durably with the origin mutation, for example in a transactional outbox. Retry until every serving target acknowledges or is removed from service. Duplicate delivery is safe. Multi-node service requires a separate replay and readiness decision for each returning child.

Authoritative bypass must reach a current origin, without a stale intermediate cache or lagging replica. If that origin is unavailable, return an explicit failure. Test the routing and origin-error policy for your application.

## Startup and replay

Enable startup quarantine on the tagged store:

```sh
-s hogan=hogan,/var/lib/hogan,512M,tags=X-Cache-Tags,readiness=required
```

This is a readiness example, not a complete capacity configuration. See [sizing](memory.md) and the [measured profile](qualification.md#tested-profile).

Each new Vinyl child gets a unique 128-bit *incarnation*, identifying that particular child process, and starts with `g_tag_startup_unready=1`. Cached delivery, fetch reservations and reusable publication remain blocked. Purges are still accepted so a controller can replay them during restoration.

A trusted controller must complete this sequence:

1. Keep the child out of cached service. Load a read-only probe VCL whose `vcl_init` logs `hogan.incarnation("hogan")` to the privileged VSL channel. Capture that literal value.
2. Replay the complete authoritative history needed to protect retained objects, or rebuild an empty store. Coordinate origin mutations across this handoff: each change must either join replay or follow it through normal acknowledged delivery.
3. Load a separate control VCL whose `vcl_init` calls `hogan.reconcile("hogan", "captured-literal")`. Supply the previously captured value, not a fresh function call.
4. Verify `hogan.ready("hogan")` for that same incarnation, select the reviewed serving VCL, and only then admit traffic. Remove obsolete inactive control VCLs.

Never retain a VCL that calls `reconcile(store, incarnation(store))`: Vinyl reruns `vcl_init` for every replacement child, which would automatically trust that child without replay. A retained literal cannot match the next child. A successful VCL load alone is also insufficient: a stale literal can be refused harmlessly while the child stays unready.

A healthy local history table cannot prove the controller delivered every invalidation. Replaying only recent missed messages cannot recover an older generation lost through corruption. Full authoritative replay or an empty rebuild must cover the content you intend to retain.

After anything but a clean stop, Hogan does the empty rebuild itself: the child starts with an empty store and `g_unclean_wipe=1` (see [the marker](persistence.md#the-marker)). It holds nothing to replay against, so step 2 has no content to protect, though invalidations sent while it was down still belong in the controller's retained history. Keep steps 1, 3 and 4: readiness is still per child, and a controller should not admit traffic on the strength of a gauge it read from a different child.

## Serving VCL and access control

Handle the authenticated purge/replay route before the receive-time readiness guard, so it remains reachable during quarantine. Restrict CLI and VCL-load access separately from HTTP purge access. An ordinary client must never be able to assert readiness or bypass freshness checks through a request header.

Use `hogan.ready(store)` in `vcl_recv` to choose explicit failure or tested authoritative bypass when the store is unready. Also check it at the final decision for cache-derived responses that could have moved outside Hogan, alongside `hogan.stale()` for the selected object. A receive-time guard cannot stop a request already waiting for delivery. Ordinary objects outside Hogan return false from `stale()`, so that check alone cannot identify every earlier Hogan dependency.

The tested diagnostic VCL restarts when its final check sees unreadiness; its receive guard then returns 503. The regression fixtures are not an authenticated production purge API. Your deployment still needs its own authentication, durable delivery, mutation barrier and bypass tests.

## Planned stops and restarts

A stop keeps the store only if it ends cleanly, and it cannot end while clients keep sending on open connections. Take the child out of rotation first, let the VCL close the remaining connections with `hogan.stopping()`, then stop it, and check for the clean-stop line in the log: the steps are in [stopping a cache that is in use](persistence.md#stopping-a-cache-that-is-in-use).

After the start, the child serves while it loads. If URLs can be purged in that time, the VCL must pass them to `hogan.purged()`, or the loader restores the purged copies: see [URL purges during restoration](persistence.md#url-purges-during-restoration). A purger that receives a 503 from that VCL must send the purge again.

## Recovering from an uncertain write

A purge write error may mean the batch committed despite the reported failure. Hogan sets `g_tag_uncertain` and blocks cached service, including held delivery decisions and new reusable publication. `reconcile()` cannot clear this state in the running child.

1. Remove the affected child from cached service and preserve all pending invalidation intent. Protect in-flight and directly addressed requests through the serving VCL checks as well as routing changes.
2. Use authoritative bypass or explicit failure while the cache is unavailable.
3. Restart against healthy storage behind `readiness=required`, then complete full authoritative replay or an empty rebuild and the incarnation-specific handoff above. A failed purge write makes the stop unclean, so the restarted child starts empty; check `g_unclean_wipe=1`.
4. Record the child identity, replay or rebuild evidence and readiness result before returning it to service.

Reopening alone does not reconcile the caller’s intent. Recovery needs a bounded, tested completion path; leaving the store blocked indefinitely preserves freshness but does not establish availability.

## What to monitor and do

- `g_tag_uncertain > 0`, or `ready()` false on a serving target: remove cached service, retain invalidations and use bypass or explicit failure.
- An increase in `c_tag_purge_fail` or `c_tag_purge_refused`: that target has not acknowledged the purge. Retain and replay it; distinguish known refusal from an ambiguous write.
- An increase in `c_persist_fail`, `c_write_fail`, or sustained `g_write_failing`: investigate storage and persistence. Record the fault; a lost write is not a normal capacity refusal.
- `g_unclean=1`: the next start empties the store. Plan for the origin refill. `g_unclean_wipe=1` after a start means it has happened.
- A rise in `g_tag_history_floor`: expect older unrelated objects to refetch. Compare externally recorded history with the store; floor and high-water gauges cannot detect every missing generation.
- Directory bytes plus `g_disk_reserve` approaching `disk=`, low filesystem space or save refusals: reduce pressure before history and recovery run out of room. Distinguish invalidated objects from reclaimed physical bytes.
- Loader completion or failure: wait for `g_loaded=1` before reading final restore counts, then check logs, persistence failures and expected inventory. The flag means the loader ended, not that it succeeded. `c_restore_skip` does not prove deletion committed.

Full object restoration need not delay serving if the history/replay handoff already proves safety. A controller that chooses to wait for restoration must also require a successful scan, no persistence failures and the expected inventory. A failed loader deletion may have committed despite its error; keep the child quarantined and recover on a healthy reopened or empty store.

See [monitoring](monitoring.md) and [stopped-store auditing](cleanup-verifier.md) for the signals and their limits. Forced compaction is not proof that recovery succeeded.

## Upgrades, rollback and rollout

Pin Hogan, its VMOD, Vinyl, RocksDB and the serving VCL together. The supported deployment profile uses one persistent Hogan store per child and `sst_index=fixed`. Record effective storage options, including `walk=`, tag limits, process-memory allowance, disk reserve and filesystem/device assumptions for your own profile. The historical qualification ran without the walker (`walk=off`) and with the write-ahead log synchronised on every batch (`sync=1`, which now needs `wal=1` beside it); its results do not qualify the new default cleanup behaviour or the default of running without the log. See [background cleanup](background-cleanup.md) before enabling a different profile.

For an upgrade, interrupted handoff, snapshot restore or rollback, preserve acknowledged invalidations or start empty and refill from the authoritative origin. Never serve a snapshot predating a purge without replay. Rehearse origin refill load, disk-space needs, node removal and bypass before rollout. See [format compatibility](storage-format.md#compatibility).

Process-crash tests do not establish power-loss durability. Run storage-loss tests only on a disposable device or VM. The [qualification record](qualification.md) distinguishes the tested software write-loss model from physical SSD power-loss assumptions.
