# VMOD reference

Import the companion VMOD built alongside `libhogan.so`:

```vcl
import hogan from "/opt/hogan/lib/libvmod_hogan.so";
```

All functions are defined in `src/vmod_hogan.vcc`. Where a function takes `store`, pass the name before `=` in `-s <store>=hogan,...` (for example `"hogan"`).

## `hogan.stale()`

```vcl
BOOL hogan.stale()
```

Checks whether the current object is unusable and should be refetched. Finds the store automatically from the object.

- **In `vcl_hit`:** Returns `true` if the object was invalidated by a tag purge, rejected at publication, or failed a lookup read. Call `return (restart);` when `true`.
- **In `vcl_deliver`:** Checks the same conditions, removes failed-header placeholders, and pre-reads any body still on disk before headers go on the wire. Skips the body read for `HEAD`, bodyless statuses, zero-length objects, and `304` responses, so call it **after** any changes to `resp.status`, `ETag`, or `Last-Modified`. Call `return (restart);` when `true`.
- **In `vcl_backend_refresh`:** Pre-reads an expired disk body before Vinyl copies it for an origin `304`. Kills the old object and returns `true` on failure so `return (retry);` fetches a full response. Does not check tags there.

Required for **both tagged and untagged stores** in `vcl_deliver` and `vcl_backend_refresh`, and additionally in `vcl_hit` for tagged stores.

See [Read failures](memory.md#read-failures) and [Configure tags](disk-tags.md#configure-tags).

## `hogan.stopping()`

```vcl
BOOL hogan.stopping(STRING store)
```

Returns `true` once Vinyl has warned the named store that the cache child is stopping, and `false` otherwise (including for unknown store names).

Call in `vcl_deliver` and `vcl_synth` to set `resp.http.Connection = "close"` so keep-alive clients disconnect and the child can flush cleanly before Vinyl's 60-second stop kill.

See [Stopping a cache that is in use](persistence.md#stopping-a-cache-that-is-in-use).

## `hogan.begin_fetch()`

```vcl
VOID hogan.begin_fetch(STRING store)
```

Reserves a unique monotonic object ID from `store` before Vinyl contacts the origin. Call in `vcl_backend_fetch` for every backend attempt on a tagged store. Fails the VCL operation if the reservation cannot be made (for example when the store is quarantined or uncertain).

A tagged response cached without a valid `begin_fetch()` reservation cannot be reused.

See [How Hogan works](how-hogan-works.md#tag-invalidation-and-freshness-races) and [Configure tags](disk-tags.md#configure-tags).

## `hogan.invalidate()`

```vcl
BOOL hogan.invalidate(STRING store, STRING tag)
```

Synchronously invalidates one exact, case-sensitive `tag` in `store`.

- Returns `true` once the new generation is written to RocksDB's `tag_gen` memtable and published to all readers.
- Returns `false` on invalid arguments, a full purge queue, exhausted IDs, or a pre-write error.
- If RocksDB returns a write error, Hogan fences cached service and later purges, and marks the next start unclean without acknowledging the purge. The fence remains until the database reopens; repair storage and deliberately restart before returning the store to service. `hogan.reconcile()` does not clear it.

Only acknowledge a purge to callers when `hogan.invalidate()` returns `true`.

See [What a successful purge means](disk-tags.md#what-a-successful-purge-means).

## `hogan.ready()`

```vcl
BOOL hogan.ready(STRING store)
```

Returns `false` when cached service for this tagged store is fenced (during `readiness=required` startup quarantine or after an uncertain write error), and `true` otherwise. It does not report aggregate child health.

Use in `vcl_recv` (after your purge route) and `vcl_deliver` to return an explicit `503` or route to an authoritative origin. Reports local child state only.

See [Serving VCL guards for `readiness=required`](tag-recovery.md#serving-vcl-guards-for-readinessrequired).

Readiness does not include `hogan.stopping()`; monitoring during drain must check stopping separately.

## `hogan.incarnation()`

```vcl
STRING hogan.incarnation(STRING store)
```

*Restricted to `vcl_init`.*

Returns the current child's unique 128-bit incarnation string for a `readiness=required` store. Load a read-only probe VCL to log this value, replay missed purges, and pass the captured literal to `hogan.reconcile()` in a separate control VCL.

Never pass `hogan.incarnation()` directly to `hogan.reconcile()` in the same VCL.

See [Startup quarantine and replay](tag-recovery.md#startup-quarantine-and-replay-readinessrequired).

## `hogan.reconcile()`

```vcl
BOOL hogan.reconcile(STRING store, STRING incarnation)
```

*Restricted to `vcl_init`.*

Clears startup quarantine on a `readiness=required` store if and only if `incarnation` matches the current child's incarnation ID. Returns `true` on success and `false` on mismatch or if the store is fenced by an ambiguous write error (which `reconcile()` never clears).

See [Controller handoff steps](tag-recovery.md#controller-handoff-steps).

## `hogan.object_id()`

```vcl
STRING hogan.object_id()
```

*Restricted to `vcl_hit` and `vcl_deliver`.*

Returns the current Hogan object's immutable 64-bit ID as an unsigned decimal string, or `null` for non-Hogan objects. Useful in debug headers or access logs to trace specific cached versions. Note that an ID proves a fetch reservation, not that the asynchronous disk save completed.

See [How Hogan works](how-hogan-works.md#tag-invalidation-and-freshness-races).
