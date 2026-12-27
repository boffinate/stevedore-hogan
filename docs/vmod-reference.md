# VMOD reference

With `vinyl-stevedore-hogan` or `varnish-stevedore-hogan`, use `import hogan;`. For a source installation under `/opt/hogan`, import the companion VMOD built alongside `libhogan.so`.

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
- **In `vcl_deliver`** call after any `std.rollback()` and changes to `resp.status`, `ETag` or `Last-Modified`. Hogan checks freshness, removes failed header placeholders and verifies the first piece of a large disk body before headers. It checks the whole body for HTTP/1.0 and ESI includes. It skips body reads for `HEAD`, bodyless statuses, empty objects and client responses of `304`. Call `return (restart);` when it returns `true`. If a later read fails during delivery, the transfer fails and Hogan invalidates the object for the next request.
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

Reserves a unique monotonic object ID from `store` before Vinyl contacts the origin. Call in `vcl_backend_fetch` for every backend attempt on a tagged store. Fails the VCL operation if the reservation cannot be made (for example when the store is uncertain).

Call this hook only on a store configured with `tags=`. Calling it with tags disabled causes a VCL error. A tagged response cached without a valid `begin_fetch()` reservation cannot be reused.

See [How Hogan works](how-hogan-works.md#tag-invalidation-and-freshness-races) and [Configure tags](disk-tags.md#configure-tags).

## `hogan.invalidate()`

```vcl
BOOL hogan.invalidate(STRING store, STRING tag)
```

Synchronously invalidates one exact, case-sensitive `tag` in `store`.

- Returns `true` once the new generation is written to RocksDB's `tag_gen` memtable and published to all readers.
- Returns `false` on invalid arguments, a full purge queue, exhausted IDs, or a pre-write error.
- If RocksDB returns a write error, Hogan fences cached service and later purges, and marks the next start unclean without acknowledging the purge. The fence remains until the database reopens; repair storage and deliberately restart before returning the store to service.

Only acknowledge a purge to callers when `hogan.invalidate()` returns `true`.

See [What a successful purge means](disk-tags.md#what-a-successful-purge-means) and [Recovering from a purge write error](disk-tags.md#recovering-from-a-purge-write-error).

## `hogan.ready()`

```vcl
BOOL hogan.ready(STRING store)
```

Returns `false` when the named tagged store is fenced after an ambiguous purge write error (or is not an active tagged store), and `true` otherwise. It reports local child state only, not aggregate child health.

You can optionally call `hogan.ready()` in VCL for a load-balancer readiness endpoint or as a `vcl_recv` / `vcl_deliver` guard (after your purge route). Readiness does not include `hogan.stopping()`; monitoring during drain must check stopping separately.

See [Recovering from a purge write error](disk-tags.md#recovering-from-a-purge-write-error).

## `hogan.object_id()`

```vcl
STRING hogan.object_id()
```

*Restricted to `vcl_hit` and `vcl_deliver`.*

Returns the current Hogan object's immutable 64-bit ID as an unsigned decimal string, or `null` for non-Hogan objects. Useful in debug headers or access logs to trace specific cached versions. Note that an ID proves a fetch reservation, not that the asynchronous disk save completed.

See [How Hogan works](how-hogan-works.md#tag-invalidation-and-freshness-races).
