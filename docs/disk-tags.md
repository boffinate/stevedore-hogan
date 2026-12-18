# Tag invalidation

Tags let an origin group related cached responses. For example, a product page and its category listing can both carry `X-Cache-Tags: product-123`. Purging `product-123` makes older matching objects unusable, whether their bodies are in RAM or on disk. The next request fetches a fresh response from the origin.

Tags are extensively tested and disabled by default. Coverage includes fetch and delivery races, origin 304 responses, restart recovery, storage failures and tag-filter collisions; see [testing and fault injection](testing.md). A tag purge does not immediately free disk space.

## Requirements for enabling tags

Each tagged store needs:

- A Hogan extension and Hogan VMOD built for the Vinyl that loads them, from the [Docker harness](building.md).
- A chosen origin response header and the matching `tags=<header>` storage option. Preserve the header in the stored response so Hogan can read its tags.
- VCL calls to reserve each fetch before origin access and check freshness at both hit selection and delivery. Setting `tags=` alone does not provide this integration; tagged responses without a successful reservation cannot be reused.
- An authorised purge route that reports success only when `hogan.invalidate()` succeeds. Retain failed invalidations for retry or reconciliation.
- For production recovery, `readiness=required` and a controller that retains invalidations, replays them and confirms readiness for each new child. Follow the [deployment and recovery procedure](production-readiness.md) to protect retained content across restarts and missed purges.

Enabling tags on an existing database clears cached objects before restoration. Plan for that origin refill and for the additional [tag memory and disk use](#storage-and-memory). The configuration below shows the storage option, origin header and VCL calls together.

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

The history goes to the memtable only, like every other write of the run, and `invalidate()` returns once that write has returned. The purge holds for every later freshness check of the run, reaches the disk at the next flush or at the clean stop's flush, and any other end of the run empties the store. See [the write-ahead log](persistence.md#the-write-ahead-log).

Any matching object older than a successful purge is stale at a final `hogan.stale()` decision made after the acknowledgement. A response already being transmitted can finish. The boundary is the final freshness check, not when a client receives the first or last byte.

`invalidate()` returns false for invalid input, a full purge queue, exhausted IDs or a failure before the history write. Do not acknowledge that purge to the caller. A real RocksDB write error may have committed despite returning an error. Hogan fences cached service, preserves the unclean marker and exits the whole cache child. Vinyl's manager replaces it when `auto_restart` is on, its default, and every Hogan store in that child starts empty. The purge request can lose its connection without a response; the caller must retain and retry it. Default legacy readiness allows automatic refill; required readiness still needs the [incarnation-specific handoff](production-readiness.md#recovering-from-an-uncertain-write).

A crash, `kill -9` or power loss empties the store at the next start (see [the marker](persistence.md#the-marker)), so the old objects a purge covered cannot come back from disk whether or not its history reached it. A process-kill test can establish recovery ordering. It cannot establish hardware power-loss durability.

## How freshness checks work

Hogan gives a backend fetch an object ID before origin access. Purges and object IDs share an increasing sequence. For each purged tag, Hogan remembers its latest purge number, called its *generation*. If an object’s ID is older than a generation for one of its tags, it is stale.

A fetch that crosses a purge for one of its eventual tags cannot publish reusable content. A purge of an unrelated tag leaves it usable. Repeated `begin_fetch()` calls in one backend task keep the reservation; a task retried after rollback reserves again.

For an origin 304, Hogan checks both the old body’s original tags and the replacement’s fetch reservation. Changing or dropping the replacement’s tags cannot hide an invalidated source while the replacement is saved in the Hogan store, and neither can moving the replacement to another storage backend while it keeps its tag header: Hogan rejects the copy, and `stale()` reports it to every request that holds it. Do not do both. If VCL stores the replacement outside Hogan and also removes its tag header, Hogan can miss a purge of the source’s tag that lands in one of two short moments while the copy is fetched and published, and the old body is then served. Ordinary non-Hogan objects return false.

Vinyl lets a Hogan store judge an object it stores before the object becomes visible. A response that VCL or Vinyl sends elsewhere, such as to Transient when it is too big to save, Hogan first sees just after Vinyl has made it visible, and before the requests waiting for that fetch and the fetch’s own request can use it. A tagged response stored there cannot be checked later, so Hogan kills it: the requests already holding it deliver it, and no later lookup finds it. If a purge of one of its tags crossed its fetch, or it is a 304 copy of an invalidated source, Hogan rejects it as well. It keeps a reference to each rejected object while any request holds one, so that `stale()` can report it; `g_tag_reject_held` counts these. A lookup that finds such an object in the moment before Hogan has judged it gets the judgment from `stale()` in `vcl_hit`, which kills the object and returns true. If something else, such as a URL purge, has killed the object in that moment, `stale()` still judges it and returns true only if Hogan would reject it. That judgment needs the fetch’s `begin_fetch()` state to recognise a 304 copy; without `begin_fetch()`, the call the VCL contract requires, a copy found in that moment is not checked against its source’s tags.

A hit newer than every purge needs no tag-record read. Otherwise, an unsaved object’s tags come from its pending save, a resident object’s digests come from its attached resident slice, and a cold stub’s packed tags come from RocksDB’s `fixed` record. Missing, malformed or unreadable records are rejected. A request can reuse its hit verdict at delivery only for the same live object ID and unchanged purge epoch.

The purge writer publishes the batch's generations into an in-memory in-flight slot, advances the high-water mark and epoch, and updates the 3-partition tag filter under a short lock before calling `rocksdb_write()`. Matching objects therefore become unusable before the purge is acknowledged; reservations, publication checks and unrelated hits proceed unlocked while the write runs. On commit, the batch is archived into a 64-slot commit ring and cleared from in-flight. A write failure preserves that view, fences cached service and exits the child for replacement. Freshness checks query the tag filter and `tag_gen` in RocksDB outside all tag locks, then revalidate under the short view lock against the in-flight batch and commit ring (retrying if the ring wrapped, and failing closed on read errors or retry exhaustion).

## Purge history and the tag filter

RocksDB's `tag_gen` column family is authoritative and retains the latest generation for every distinct purged tag without trimming or raising a history floor. Re-purging a tag overwrites its entry in place. Unrelated cached objects are never invalidated merely because many other distinct tags were purged.

Because `tag_gen` is not trimmed, its size grows with the total number of distinct tags ever purged on that store (around 25.6 bytes per compressed SST key in measurements; only emptying the store shrinks it). That table counts toward `disk=` and `g_disk_reserve`, its last-level Bloom filter blocks share the `blockcache=` budget, and startup scans all of `tag_gen` synchronously (followed by checking restored tagged objects in the loader) within `startup_timeout` / `cli_timeout`. Plan `blockcache=`, `disk=` and `startup_timeout` accordingly when a workload purges millions of unique tags over a store's lifetime; see [sizing the startup timeout](persistence.md#sizing-the-startup-timeout).

To keep common hits from reading `tag_gen` in RocksDB on every tag digest, a tagged store allocates a fixed-size 3-partition 64-bit generation upper-bound filter in RAM (`tag_filter=32M` by default; `tag_filter=0` disables the filter and checks `tag_gen` directly). Recording a purge raises one bucket per partition to at least the purge generation; querying a tag digest takes the minimum across its three buckets. If that upper bound is at most the object's ID, the tag cannot have been purged since the object was fetched and the `tag_gen` lookup is skipped with zero false negatives. Collisions produce only false positives, which fall through to an exact `tag_gen` point lookup in RocksDB (where `tag_gen` retains Bloom filters on its last level as well as upper levels).

The default `32M` filter holds 4,194,304 64-bit buckets across three partitions (~1,398,101 per partition). With $N$ distinct tags purged since an object was fetched, the per-digest false-positive fall-through rate is roughly $(1 - e^{-N / 1{,}398{,}101})^3$: about 2.7% at 500,000 distinct purges, 13% at 1,000,000, and 44% at 2,000,000, compounding across the tags on an object (at 1,000,000 distinct purges, roughly half of 5-tag objects perform at least one exact `tag_gen` lookup). If older cached objects routinely survive more than ~1,000,000 distinct purges, raise `tag_filter=` (up to `4G`, for example `tag_filter=64M` or `tag_filter=128M`) so older objects continue skipping exact lookups.

On open, Hogan validates `tag_gen`, rejects stores with a nonzero legacy `tag_gen_floor` (start from an empty database directory for those), advances its ID allocator beyond all saved IDs and purge generations, and populates the tag filter in one pass over `tag_gen`. Corrupt history prevents opening the store. The loader removes stale object records without reading bodies before the child accepts a request or a purge; with `tag_filter=0` or a saturated filter, restoring tagged objects performs exact `tag_gen` lookups during that startup pass.

## Storage and memory

Format 5 stores generations in the `tag_gen` column family and each object’s sorted, distinct 128-bit tag digests in a versioned suffix of its `fixed` record. Untagged objects have an explicit untagged encoding. The `meta`, `fixed` and `body` records commit together. See [storage format](storage-format.md).

With `tags=`, Hogan defaults to `reaper=on`. The reaper scans saved records after tag purges and uses a registry that costs about 17 bytes per live tagged object. By default, the reaper groups purges for 5 s, scans fixed records up to the newest purge generation and waits at least 60 s after each pass before starting another. Set `reaper=off` to skip background cleanup and the registry. Hogan rejects either setting without `tags=`.

Cleanup is best effort. A scan can miss unsaved objects and saves still in progress. The `hogan.stale()` checks at hit and delivery remain authoritative in both modes. Outstanding readers delay deletion, and compaction and blob garbage collection reclaim disk space later.

Memory outside the configured RAM size includes the fixed `tag_filter=` allocation (`32M` by default when `tags=` is set), `tag_gen` RocksDB buffers and pending decoded tags.

Pending memberships use 4,096 hash buckets, costing 32 KiB on 64-bit builds, plus nodes and tag sets bounded by the pending-memory limit. Only uncommitted memberships retain decoded tags. Lookup work normally follows the bucket population; collisions can still create a linear chain. `g_tag_pending_bytes` counts live node and tag-set allocations, not the bucket directory. It returns to zero after saves drain.

The disk reserve includes tag-history write buffers, pending-publication space and the actual sizes of metadata SST files. Directory scans and forced flushes include `tag_gen`. Untagged disk-cap measurements alone do not establish capacity under tagged churn.

## VMOD reference

| Function | Use |
|---|---|
| `begin_fetch(store)` | Reserve an object ID in `vcl_backend_fetch`, before origin access. Failure fails the VCL operation. |
| `invalidate(store, tag)` | Invalidate one tag synchronously; true means its generation is written and published. |
| `stale()` | Check the selected object in hit and delivery; restart on true. In backend refresh, retry on true after an unreadable old body. It finds the store from the object. |
| `ready(store)` | Read local service readiness. It does not discover missed external purges. |
| `incarnation(store)` | In `vcl_init` only, read the identity of the current child for a required-readiness store. |
| `reconcile(store, incarnation)` | In a separately loaded control VCL’s `vcl_init`, clear startup quarantine for that child after external replay or an empty rebuild. It cannot clear an ambiguous-write block. |
| `object_id()` | In `vcl_hit` or `vcl_deliver`, get the selected Hogan object’s decimal ID, or null outside Hogan. Useful for audits; it proves a reservation, not a completed save. |

See [testing and fault injection](testing.md) for regression tests and failure fixtures, and [deployment and recovery](production-readiness.md) for application responsibilities.
