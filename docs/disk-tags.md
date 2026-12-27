# Tag invalidation

Tags let your origin group related cached responses (for example, `X-Cache-Tags: product-123, catalogue`). Purging `product-123` immediately invalidates every older cached object with that tag, whether its body is in RAM or on disk.

Tags are disabled by default. To understand how Hogan's shared generation counter, mid-fetch race protection, and 3-partition RAM filter work, see [How Hogan works](how-hogan-works.md#tag-invalidation-and-freshness-races).

## Requirements

To enable tags on a store, you need all four pieces:

1. `libhogan.so` and `libvmod_hogan.so` built for the exact engine version loading them (see [Building and installing](building.md)).
2. `tags=<header>` in `-s hogan=...`, with your origin returning that header and your VCL preserving it in cached responses.
3. The VCL calls below (`hogan.begin_fetch()`, `hogan.stale()` in `vcl_hit`, `vcl_deliver`, and `vcl_backend_refresh`, `hogan.stopping()`, and the final-restart `pass` guard). Setting `tags=` alone is not enough: responses without a `begin_fetch()` reservation cannot be reused.
4. An authenticated purge route calling `hogan.invalidate(store, tag)`. Treat a `false` return or dropped connection as an incomplete purge and retry it.

Enabling tags on an existing database, changing the tag header name, or re-enabling tags clears existing cached objects at startup. Plan for an origin refill and for the extra [tag memory](memory.md#tag-memory-when-tags-is-enabled).

## Configure tags

Start `vinyld` or `varnishd` with `tags=<header>`. These examples use a source build under `/opt/hogan`. With either Hogan package, keep the [packaged service paths](../README.md#2-run), add `tags=X-Cache-Tags` to the store options and use `import hogan;` in VCL.

```sh
vinyld -f /etc/vinyl/default.vcl \
    -E /opt/hogan/lib/libhogan.so \
    -s hogan=hogan,/var/lib/hogan,2G,tags=X-Cache-Tags
```

Merge the subroutines from the tested reference VCL ([vcl/hogan_tags.vcl](../vcl/hogan_tags.vcl)) into your VCL, replacing `"hogan"` with your store name and adapting `purge_clients` to your access control:

```vcl
import hogan from "/opt/hogan/lib/libvmod_hogan.so";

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
    # Pass on the final restart so rapid purges never cause a 503.
    # Keep 4 aligned with Vinyl's max_restarts parameter.
    if (req.restarts >= 4) {
        return (pass);
    }
}

sub vcl_backend_fetch {
    hogan.begin_fetch("hogan");
}

sub vcl_hit {
    if (hogan.stale()) { return (restart); }
}

sub vcl_deliver {
    if (hogan.stale()) { return (restart); }
    if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
}

sub vcl_synth {
    if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
}

sub vcl_backend_refresh {
    if (hogan.stale()) { return (retry); }
}
```

Have the origin return a single comma-separated header:

```http
X-Cache-Tags: product-123, catalogue
```

To invalidate, send an authorised `PURGE` request with `X-Purge-Tag: product-123`. Each call invalidates one exact tag in one store.

### Important VCL rules

- **Call `hogan.stale()` in both `vcl_hit` and `vcl_deliver`:** A purge can land between hit lookup and delivery, and backend misses/304s skip `vcl_hit` entirely. In `vcl_deliver`, call `hogan.stale()` after any changes to `resp.status`, `ETag`, or `Last-Modified`.
- **Keep `req.restarts >= 4` aligned with `max_restarts`:** A fetch crossed by a purge is rejected and restarts every waiting request. Passing on the last restart sends the request straight to the origin instead of failing with HTTP 503. Place this check after your purge route and any `hogan.ready()` guard.
- **304 revalidation rule:** Hogan checks both the old source object's tags and the new fetch reservation on a `304 Not Modified`. Never simultaneously move a `304` copy out of Hogan (for example into `Transient` or `malloc`) *and* strip its tag header. Either keep the copy in Hogan or keep its tag header intact.

## Header syntax and limits

Tags are comma-separated, case-sensitive ASCII HTTP tokens (`foo`, `Foo`, and `foobar` are distinct). Whitespace around tokens is allowed, and duplicate tokens are deduplicated. Empty tokens, repeated tag headers, embedded NUL bytes, or invalid token characters prevent reusable tagged caching.

Per-store limits:

- 512 tags and 16 KiB per response header.
- 16 MiB of pending uncommitted tag sets (`g_tag_pending_bytes`).
- 4,096 concurrent tracked backend fetches.
- 16 queued or running purge jobs (`g_tag_purge_jobs`).

Tagged responses without a valid `begin_fetch()` reservation, or diverted to `Transient` storage (for example when too big for `disk=`), are never shared by later lookups: waiting requests receive them (or restart if a purge crossed the fetch), and the object is immediately killed for future requests. Private responses are never tagged.

## What a successful purge means

`hogan.invalidate(store, tag)` returns `true` only after Hogan writes the new generation to RocksDB's `tag_gen` memtable and makes it visible to all readers. It does not wait for queued body saves or scan matching objects.

- Every `hogan.stale()` check after `invalidate()` returns `true` rejects older matching objects. A response already streaming to a client can finish.
- Like all ordinary writes, `tag_gen` skips the WAL and flushes to disk on memtable flush or clean stop. Any crash or unclean stop empties the whole store at next start, so invalidated objects never come back.
- `invalidate()` returns `false` on invalid arguments, a full purge queue, exhausted IDs, or a pre-write error. Do not acknowledge that purge to callers.
- If RocksDB returns a write error during `invalidate()`, Hogan fences cached service and further purges, and marks the next start unclean. It keeps the child running so the fault remains visible. Retain and retry the unacknowledged purge only after repairing storage and deliberately stopping and starting the store; see [Recovering from a purge write error](#recovering-from-a-purge-write-error).

## Purge history and the tag filter

RocksDB's `tag_gen` column family stores the latest purge generation for every distinct purged tag and is never trimmed. Re-purging an existing tag overwrites its entry in place.

Because `tag_gen` grows with the total number of distinct tags ever purged on the store (~25.6 bytes per compressed SST key; only starting empty resets it), remember that `tag_gen` counts toward `disk=`, shares `blockcache=` for its Bloom filters, and is scanned synchronously at startup (~0.4 s per million distinct tags).

To keep normal cache hits from reading `tag_gen` in RocksDB, Hogan keeps a fixed-size 3-partition 64-bit upper-bound filter in RAM (`tag_filter=32M` by default; `0` disables it; max `4G`). When a tag has not been purged since an object was fetched, the filter proves it in RAM with zero false negatives. Collisions fall through to an exact `tag_gen` lookup in RocksDB (accelerated by bottom-level Bloom filters).

### Sizing `tag_filter=`

The default `32M` filter holds ~1.4 million buckets per partition. As distinct tags are purged *after* an object was cached, the chance of a false-positive fall-through to RocksDB rises:

| Distinct tags purged since object was cached | Per-tag fall-through (`tag_filter=32M`) |
|---|---|
| 500,000 | ~2.7% |
| 1,000,000 | ~13% |
| 2,000,000 | ~44% |

Watch `c_tag_filter_skip / c_tag_digests_checked` alongside `c_tag_gen_match / c_tag_gen_lookup` in [Monitoring](monitoring.md#tags-and-restoration). If long-lived objects survive more than ~1 million distinct purges and your skip rate drops, raise `tag_filter=` (for example `tag_filter=64M` or `tag_filter=128M`) and consider raising `blockcache=`.

## Background tag reaper

With `tags=` enabled, Hogan runs a background tag reaper (`reaper=on` by default) so cold purged objects do not waste stub RAM or push valid objects out of `objects=` / `disk=` caps.

- The reaper coalesces purges for 5 seconds, scans `fixed` records up to the newest purge generation, removes matching stale objects, and waits at least 60 seconds after a pass before starting another.
- It uses an in-RAM object registry costing ~17 bytes per live tagged object (`g_tag_registry_bytes`), plus up to 6 MiB for active purge digest tables.
- Cleanup is best effort: `hogan.stale()` remains authoritative for freshness even if an object is still in flight or not yet reaped.
- Set `reaper=off` to disable background cleanup and remove the registry memory overhead. Both `reaper=on` and `reaper=off` are rejected unless `tags=` is set.

## Recovering from a purge write error

Tag purges differ from URL purges and bans because they must update persistent state. URL purges and bans take effect immediately in Vinyl's RAM hash table and ban list, while `hogan.invalidate()` updates the in-RAM tag filter and writes synchronously to RocksDB's `tag_gen` column family.

If RocksDB returns an error during `hogan.invalidate()`, Hogan cannot tell whether the batch committed. Rather than risk serving stale content, it sets `g_tag_uncertain=1`, blocks cached service (`hogan.ready()` returns `false`, `hogan.stale()` rejects objects, and `hogan.begin_fetch()` fails), refuses further purges in the same child, keeps `hogan.open` on disk so the next start empties the store, and leaves the child running so the fault stays visible instead of looping restarts. Repairing the underlying storage fault does not unlock the live store.

1. **Confirm and drain:** Check `vinylstat -n INSTANCE -1 -f 'HOGAN.*'` alongside `vinyladm -n INSTANCE status` to confirm `g_tag_uncertain=1` on the affected store. Drain traffic that depends on the store and retain every purge that returned `false` or lost its connection.
2. **Fix storage without bypassing the fence:** Preserve the Vinyl logs and RocksDB `LOG`, then fix the storage fault. Do not remove `hogan.open`, bypass the directory lock, or restore a pre-purge snapshot.
3. **Stop and start cleanly:** Run `vinyladm -n INSTANCE stop`, confirm the child is stopped with `vinyladm -n INSTANCE status`, and then run `vinyladm -n INSTANCE start`. Because `hogan.open` remains on disk, the store starts empty with `g_unclean_wipe=1`.
4. **Verify and return traffic:** Verify `MGT.child_start` and `g_unclean_wipe=1`, retry the retained purges, and confirm a fresh origin fetch followed by a cache hit before returning traffic.

You can optionally use `hogan.ready("hogan")` in VCL for a `/ready` health check or a `vcl_recv` fast-fail or origin bypass when a store is fenced. Remember two limits: ordinary crashes and OOM kills still trigger Vinyl's normal child restart and wipe the store, and fencing handles returned RocksDB write errors rather than an indefinitely hung disk.

For all VMOD function signatures and details, see [VMOD reference](vmod-reference.md).
