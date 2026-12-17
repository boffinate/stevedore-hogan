# Tag invalidation

Tags let an origin group related cached responses. For example, a product page and its category listing can both carry `X-Cache-Tags: product-123`. Purging `product-123` makes older matching objects unusable, whether their bodies are in RAM or on disk. The next request fetches a fresh response from the origin. Tagged stores also remove invalidated objects in the background by default (`walk=on`).

Tags are extensively tested and disabled by default. Coverage includes fetch and delivery races, origin 304 responses, restart recovery, storage failures and purge-history cleanup; see [testing and fault injection](testing.md). A tag purge does not immediately free disk space.

## Requirements for enabling tags

Each tagged store needs:

- A Hogan extension and Hogan VMOD built for the Vinyl that loads them, from the [Docker harness](building.md).
- A chosen origin response header and the matching `tags=<header>` storage option. Preserve the header in the stored response so Hogan can read its tags.
- VCL calls to reserve each fetch before origin access and check freshness at both hit selection and delivery. Setting `tags=` alone does not provide this integration; tagged responses without a successful reservation cannot be reused.
- An authorised purge route that reports success only when `hogan.invalidate()` succeeds. Retain failed invalidations for retry or reconciliation.
- For production recovery, `readiness=required` and a controller that retains invalidations, replays them and confirms readiness for each new child. Follow the [deployment and recovery procedure](production-readiness.md) to protect retained content across restarts and missed purges.

Enabling tags on an existing database clears cached objects before restoration. Plan for that origin refill and for the additional [tag memory and cleanup work](#storage-and-memory). The configuration below shows the storage option, origin header and VCL calls together.

## Configure tags

Build through the [Docker harness](building.md). Tags need no change to Vinyl. Load both libraries from that build:

```sh
vinyld -f /etc/vinyl/default.vcl \
    -E /opt/hogan/lib/libhogan.so \
    -s hogan=hogan,/var/lib/hogan,2G,tags=X-Cache-Tags
```

The following VCL shows the tag calls, connection-close handling on stop, and a purge route restricted to loopback callers. It matches the tested canonical reference VCL at [vcl/hogan_tags.vcl](../vcl/hogan_tags.vcl). Merge the subroutines into your own VCL and adapt the access control to your deployment. This basic example uses the default `readiness=legacy`; production recovery needs [required readiness](production-readiness.md#startup-and-replay) and its additional serving VCL checks.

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
    # The last attempt: 4 is the default max_restarts.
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

Have the origin return a single stored response header, for example:

```http
X-Cache-Tags: product-123, catalogue
```

Then send an authorised request to the cache with method `PURGE` and header `X-Purge-Tag: product-123`. The store argument, `"hogan"`, must match the name before `=` in `-s`. Each call invalidates one exact tag in one store. There is no multi-store or soft-purge operation.

Keep the calls in both `vcl_hit` and `vcl_deliver`: an object selected before a purge may still be waiting to deliver afterward. In `vcl_deliver`, call `stale()` after changes to `resp.status`, `ETag` or `Last-Modified`. It also reads a body still on disk so a read failure can restart before headers are sent. The `vcl_backend_refresh` call checks that an old body reused after an origin 304 is readable; it does not check tags there. See [read failures](memory.md#read-failures).

Every request that a rejected response reaches restarts: the request that started the fetch, in `vcl_deliver`, and each request that was waiting for that fetch, in `vcl_hit`. A restart uses one of the request's `max_restarts`, four by default, and Vinyl answers a request that needs a fifth with a 503. A response is rejected when a purge of one of its tags arrives while it is being fetched. So a request would get that 503 if purges of its tags kept arriving faster than the origin answers, across five fetches of the same URL in a row.

The `req.restarts == 4` check in `vcl_recv` prevents it: a request on its last restart is passed to the origin, and its response is delivered without being cached. Keep the number equal to `max_restarts`, and put the check after your purge route and any readiness guard. A purge that arrives during that one fetch is not applied to its response, as for any passed request.

Enabling tags on an existing database, changing the tag-header name, or re-enabling tags after disabling them clears cached objects before restoration. Hogan records the configuration change and retains its object-ID high-water mark. Objects saved under the old configuration cannot safely be assumed to have the new tags.

## Header syntax and limits

Tags are comma-separated, case-sensitive ASCII HTTP tokens. Whitespace around a token is allowed. `foo`, `Foo` and `foobar` are different tags. Duplicate tokens are compacted; empty tokens, repeated header fields, embedded zero bytes and invalid token characters prevent reusable tagged publication.

Current per-store limits are:

- 512 tokens and 16 KiB in one tag header.
- 16 MiB of pending tag-membership allocations, excluding allocator bookkeeping.
- 4,096 captured backend tasks.
- Sixteen waiting or running purge jobs.

A tagged response without a successful `begin_fetch()` reservation cannot be reused. Neither can a tagged response allocated in Transient, including short-lived responses and allocation fallbacks: the requests that waited for its fetch receive it and no later request finds it. If one of its tags was purged while it was being fetched, `hogan.stale()` is true for it and those requests restart. Private responses are excluded from tagging.

## What a successful purge means

`hogan.invalidate()` returns true only after Hogan has written the new purge history and made it visible to readers. It does not wait for ordinary queued saves or walk every matching object.

By default the history goes to the memtable only, like every other write of the run, and `invalidate()` returns once that write has returned. The purge holds for every later freshness check of the run, reaches the disk at the next flush or at the clean stop's flush, and any other end of the run empties the store. With `wal=1` the purge is also synchronised to the write-ahead log before `invalidate()` returns, regardless of `sync=`. See [the write-ahead log](persistence.md#the-write-ahead-log).

Any matching object older than a successful purge is stale at a final `hogan.stale()` decision made after the acknowledgement. A response already being transmitted can finish. The boundary is the final freshness check, not when a client receives the first or last byte.

`invalidate()` returns false for invalid input, a full purge queue, exhausted IDs or a write failure. Do not acknowledge that purge to the caller. A real RocksDB write error may have committed despite returning an error. Hogan then blocks cached service and further purges until the database reopens; the caller must retain the failed invalidation and [reconcile after restart](production-readiness.md#recovering-from-an-uncertain-write). Such a failure also makes the next start empty the store.

A crash, `kill -9` or power loss empties the store at the next start (see [the marker](persistence.md#the-marker)), so the old objects a purge covered cannot come back from disk whether or not its history reached it. A process-kill test can establish recovery ordering. It cannot establish hardware power-loss durability.

## How freshness checks work

Hogan gives a backend fetch an object ID before origin access. Purges and object IDs share an increasing sequence. For each purged tag, Hogan remembers its latest purge number, called its *generation*. If an object’s ID is older than a generation for one of its tags, it is stale.

A fetch that crosses a purge for one of its eventual tags cannot publish reusable content. A purge of an unrelated tag leaves it usable. Repeated `begin_fetch()` calls in one backend task keep the reservation; a task retried after rollback reserves again.

For an origin 304, Hogan checks both the old body’s original tags and the replacement’s fetch reservation. Changing or dropping the replacement’s tags cannot hide an invalidated source while the replacement is saved in the Hogan store, and neither can moving the replacement to another storage backend while it keeps its tag header: Hogan rejects the copy, and `stale()` reports it to every request that holds it. Do not do both. If VCL stores the replacement outside Hogan and also removes its tag header, Hogan can miss a purge of the source’s tag that lands in one of two short moments while the copy is fetched and published, and the old body is then served. Ordinary non-Hogan objects return false.

Vinyl lets a Hogan store judge an object it stores before the object becomes visible. A response that VCL or Vinyl sends elsewhere, such as to Transient when it is too big to save, Hogan first sees just after Vinyl has made it visible, and before the requests waiting for that fetch and the fetch’s own request can use it. A tagged response stored there cannot be checked later, so Hogan kills it: the requests already holding it deliver it, and no later lookup finds it. If a purge of one of its tags crossed its fetch, or it is a 304 copy of an invalidated source, Hogan rejects it as well. It keeps a reference to each rejected object while any request holds one, so that `stale()` can report it; `g_tag_reject_held` counts these. A lookup that finds such an object in the moment before Hogan has judged it gets the judgment from `stale()` in `vcl_hit`, which kills the object and returns true. If something else, such as a URL purge, has killed the object in that moment, `stale()` still judges it and returns true only if Hogan would reject it. That judgment needs the fetch’s `begin_fetch()` state to recognise a 304 copy; without `begin_fetch()`, the call the VCL contract requires, a copy found in that moment is not checked against its source’s tags.

A hit newer than every purge needs no tag-record read. Otherwise, an unsaved object’s tags come from its pending save, and a committed object’s packed tags come from RocksDB’s `fixed` record. Missing, malformed or unreadable records are rejected. No decoded tag list stays permanently with a resident object or disk-only stub. A request can reuse its hit verdict at delivery only for the same live object ID and unchanged history counter and floor.

The purge writer installs the complete new history under a short lock before it writes it. Matching objects therefore become unusable before the purge is acknowledged; reservations, publication checks and unrelated hits can proceed while the write is made and, with `wal=1`, synchronised. A write failure fences cached service rather than rolling history back. A separate change lock prevents another purge or history retirement from changing the in-flight transaction. Fixed-record disk reads run outside the history-view lock and are checked against the current view afterward.

## History limits

The history table holds the latest generation for each distinct purged tag. Re-purging a tag replaces its entry. The default capacity is `objects=`, or `1048576` entries without an object cap; use a positive decimal count such as `tag_history=2000000` to override it.

When a purge finds the table full, Hogan removes the oldest entries and raises a persisted *floor* to cover them. A trim makes room for 4,096 entries, or one quarter of the limit when the limit is below 16,384. Every object older than that floor becomes stale, including objects with unrelated tags or no tags. This keeps memory bounded without forgetting an invalidation, at the cost of extra origin refetches. A tag purged again in that batch keeps its new generation even if the old one was selected for trimming, unless the batch itself exceeds the history limit.

By default, `walk=on` [background cleanup](background-cleanup.md#retiring-purge-history) removes entries proven unnecessary without raising the floor. Explicit `walk=kill` removes stale objects but retains their purge history, so sustained distinct-tag purges eventually force a trim. History is never discarded merely because time has passed.

The RAM table starts at 24 KiB and grows with its contents, up to about 32 bytes per configured entry at the limit. At the default limit, that is about 33.6 MB. `walk=on` can shrink an underused table; restart also sizes it to the retained history. See [history memory](memory.md#purge-history-memory) for temporary allocations and rebuild costs.

On open, Hogan validates history and advances its ID allocator beyond all saved IDs, purge generations and the floor. Corrupt history prevents opening the store. The loader removes stale object records without reading bodies. History loads before the loader runs, and the whole store is restored before the child accepts a request or a purge.

## Storage and memory

Format 5 stores generations in the `tag_gen` column family and each object’s sorted, distinct 128-bit tag digests in a versioned suffix of its `fixed` record. Untagged objects have an explicit untagged encoding. The `meta`, `fixed` and `body` records commit together. See [storage format](storage-format.md).

The current implementation has no tag-to-object disk index. Its [background walker](background-cleanup.md) scans object tag records and pending saves after purges. The default `walk=on` removes invalidated objects and retires unneeded history; `walk=kill` performs only object removal. With `walk=off` or `walk=count`, objects wait for a stale lookup, expiry or capacity eviction. Objects keep their memory and capacity charge until outstanding readers release them, and physical bytes are reclaimed later by compaction and blob garbage collection. Purge completion and disk-space recovery remain separate events.

Memory outside the configured RAM size includes the history table and pruning workspace, `tag_gen` buffers, pending decoded tags and a pointer-only object registry. The registry grows individual shards at 75% occupancy and releases an empty shard’s pointer array; partly populated shards retain capacity.

Pending memberships use 4,096 hash buckets, costing 32 KiB on 64-bit builds, plus nodes and tag sets bounded by the pending-memory limit. Only uncommitted memberships retain decoded tags. Lookup work normally follows the bucket population; collisions can still create a linear chain. `g_tag_pending_bytes` counts live node and tag-set allocations, not the bucket directory. It returns to zero after saves drain.

The disk reserve includes tag-history write buffers, pending-publication space and the actual sizes of metadata SST files. Directory scans and forced flushes include `tag_gen`. Untagged disk-cap measurements alone do not establish capacity under tagged churn.

## VMOD reference

| Function | Use |
|---|---|
| `begin_fetch(store)` | Reserve an object ID in `vcl_backend_fetch`, before origin access. Failure fails the VCL operation. |
| `invalidate(store, tag)` | Invalidate one tag synchronously; true means its generation is written and published; with `wal=1` it is synchronised to the log first. |
| `stale()` | Check the selected object in hit and delivery; restart on true. In backend refresh, retry on true after an unreadable old body. It finds the store from the object. |
| `ready(store)` | Read local service readiness. It does not discover missed external purges. |
| `incarnation(store)` | In `vcl_init` only, read the identity of the current child for a required-readiness store. |
| `reconcile(store, incarnation)` | In a separately loaded control VCL’s `vcl_init`, clear startup quarantine for that child after external replay or an empty rebuild. It cannot clear an ambiguous-write block. |
| `object_id()` | In `vcl_hit` or `vcl_deliver`, get the selected Hogan object’s decimal ID, or null outside Hogan. Useful for audits; it proves a reservation, not a completed save. |

See [testing and fault injection](testing.md) for regression tests and failure fixtures, and [deployment and recovery](production-readiness.md) for application responsibilities.
