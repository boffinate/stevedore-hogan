# Memory sizing and disk reads

The RAM size in `-s hogan=hogan,/var/lib/hogan,2G` covers cached bodies and object headers. It is not a limit on process memory. Allow separately for RocksDB, one small in-memory record per saved object, pending writes, tag history and Vinyl itself. Use [`objects=`](storage-limits.md#limiting-object-count) to control the object population.

## RocksDB buffers

RocksDB can use up to three body write buffers of `memtable=` bytes, plus two buffers of a quarter of that size for each of `meta` and `fixed` (`small_memtable_div=4`), plus two of one eighth for the default column family, which holds ban keys and the purge history's floor. Add the shared `blockcache=` budget:

```text
3 × memtable + 2 × memtable/4 + 2 × memtable/4 + 2 × memtable/8 + blockcache
= 4.25 × memtable + blockcache
```

Without the write-ahead log no flush is forced by the log's size, so each family tends to fill its buffer before it flushes. With `wal=1` the default family is not given those two buffers: it keeps RocksDB's 64 MiB buffer size, and flushes forced by the log's size keep it small in practice, so allow `4 × memtable + blockcache` there.

With default settings and tags disabled, those budgets add up to 1,104 MiB beside a `2G` RAM size, 152 MiB beside `256M`, and 84 MiB beside `128M` or less. They exclude the writer’s current batch, Vinyl’s memory and allocator overhead.

`small_memtable_div=<d>` changes the buffers of `meta` and `fixed`, and of `tag_gen` with tags, to `memtable/d` each; the default family's stay at one eighth. `small_memtable_div=8` gives `3.75 × memtable + blockcache`. Bloom filter blocks (`read_filter=`) are held in the `blockcache=` budget and add nothing to these figures.

The default memtable is one eighth of the RAM size, with a minimum of `16M` and maximum of `256M`. For example, a `256M` RAM size gets `memtable=32M`. An explicit setting overrides that calculation. Smaller buffers reduce memory but cause more flushes and can increase compaction work.

With tags enabled, the `tag_gen` buffers add up to another half of `memtable=`, two buffers of a quarter each. The purge-history table, temporary trim lists, object registry, pending tag sets and background-walker workspace also use memory outside the RAM size. Pending tags have a fixed 4,096-bucket directory, 32 KiB on 64-bit builds, plus live allocations counted by `g_tag_pending_bytes`. The directory stays allocated when that gauge returns to zero. See [tag storage and memory](disk-tags.md#storage-and-memory).

The writer’s batch can hold up to `queue=` bytes of copied save records in addition to the queued objects. Without `disk=`, a single save larger than `queue=` is allowed into an empty queue and can also make the batch exceed that size. Budget for both queued objects and copied records, including this exception.

## Purge history memory

A tagged store’s history table normally starts at 1,024 slots of 24 bytes, or 24 KiB; a small `tag_history=` limit reduces that initial size. It doubles before becoming more than three quarters full, up to the size needed for `tag_history=` entries. At the default limit of 1,048,576 entries, the largest table has 1,398,102 slots and uses about 33.6 MB. This allocation follows actual retained history rather than reserving the maximum at startup.

With `walk=on`, the walker rebuilds the table smaller when occupancy falls below one eighth. It chooses a size at most one quarter full, so subsequent growth and shrinkage need a substantial change in population. Restart loads a table sized for the history then retained. `walk=kill` does not retire history or shrink it during operation.

Both tables coexist during a rebuild. Full-history trimming also needs temporary lists, at most 48 bytes per dropped entry, normally under 200 KB. `g_tag_history_bytes` reports the current table, `g_tag_history_peak_bytes` includes copies and trim workspace, and `c_tag_history_rebuild` counts rebuilds during operation.

History changes are serialised separately from hit readers. A trim chooses old entries before taking the lock that orders new IDs and purges. A rebuild fills the new table while hit checks use the old one, then briefly locks the reader view to swap them. Fetch starts and purges can still wait for copying: the generation unit test in an arm64 Docker VM measured the largest growth step at 20–22 ms for the default history limit and 147–153 ms with `objects=3600000`, with the view swap under a microsecond. These are test observations, not latency guarantees.

If growth or trim-list allocation fails, Hogan refuses the purge before writing anything; a later purge can retry. A failed shrink allocation leaves the existing table for a later pass.

## Memory per object

Hogan keeps a small *stub* for an object whose body and headers have left RAM. Vinyl also keeps its own object structures. The following measurements use jemalloc allocation classes; they are not a portable total-memory formula.

| Allocation | Size | Lifetime | Charged to the RAM size? |
|---|---|---|---|
| Object structure and stored headers | About 304 bytes charged, 320 bytes allocated with typical headers | While headers are resident | Yes |
| `hogan_st` allocation wrapper | 80 bytes per allocation | One for headers and one per resident body chunk | No |
| `hogan_obj` stub | 48 bytes; 80 bytes with an inline 27-byte Vary value | Until the object is freed | No |
| `hogan_res` resident state | 64 bytes | While the object is resident | No |
| Resident tag-digest slice (`tags=` only) | 16 bytes per distinct tag | While saved or post-purge checked and resident | Yes |
| `hogan_rec` save record | 72 bytes requested, 80 bytes allocated | While a save is queued | No |
| Vinyl objcore, objhead and related structures | About 408 bytes in the measured workload | Until the object is freed | No |

Exact Vary strings share a store dictionary bounded to 4,096 strings and 1 MiB, including table allocations. When it fills, stubs store Vary bytes inline. Disk records always retain the raw Vary encoding. Dictionary entries live until process exit because object destruction can follow storage close. Tagged stores also attach an eviction-safe copy of the object's sorted 128-bit tag digests to `hogan_res` once saved or checked after a purge; those digest bytes are charged to the configured RAM size and freed when the object is evicted or destroyed.

## Eviction and reloading

When RAM fills, Hogan evicts idle objects that have already been saved. It drops their bodies, headers and ESI data, leaving the stub and Vinyl’s bookkeeping. A later request reads the object from RocksDB. This keeps the object cached, unlike a capacity eviction, which [removes it entirely](storage-limits.md#how-objects-are-removed).

The stub contains VXID, Vary, body length and object flags. Vinyl can match Vary, expire or free an object without reading its body. Private and hit-for-miss objects use Vinyl’s simple storage methods and are not saved. The same fallback applies when a Vary value exceeds 65,535 bytes or a stub cannot be allocated.

A delivery normally reads headers, ESI data and body together in one RocksDB `Get`, evicting other saved objects if necessary. A header-only access, such as `obj.http` in VCL or a ban check, reads just the headers and ESI data. A later delivery then reads the body separately.

Header-only accesses can hold Vinyl’s object-head lock, and their callers cannot handle allocation failure. They therefore allocate beyond the RAM target instead of evicting objects. Hogan puts these objects at the front of its eviction list; the writer reclaims the excess even if no new fetch follows. `c_overcommit`, `g_overcommit_bytes` and `c_reclaim` show this work.

An `obj.http` ban can make the ban lurker read every evicted object’s headers. A ban using `req.*` must be checked at lookup, which can block other lookups of the same URL for one disk read.

Body reloads also exceed the RAM target when everything else is being saved or delivered, or concurrent allocations take the space just freed. Hogan completes the reload because refusing after response headers have gone out would truncate the response. Ordinary fetch allocations can still fail when RAM is full, causing Vinyl to remove objects through its LRU.

## Read failures

Import the companion VMOD and add these checks, even if tags are disabled:

```vcl
import hogan from "/opt/hogan/lib/libvmod_hogan.so";

sub vcl_deliver {
    if (hogan.stale()) { return (restart); }
}

sub vcl_backend_refresh {
    if (hogan.stale()) { return (retry); }
}
```

In `vcl_deliver`, `hogan.stale()` removes a placeholder left by a failed header read. It also reads any body still on disk before headers are sent. If that read fails, it kills the object and returns true; the restart fetches a fresh copy from the origin. ESI includes run this check too, so an unreadable include can be fetched again.

Call it after changes to `resp.status`, `ETag` or `Last-Modified`: it skips the body read for HEAD, a status without a body, an empty object or a response that will be 304. A check in `vcl_hit` alone cannot catch failures during the later delivery reload.

In `vcl_backend_refresh`, after an origin 304, the check reads the old body before Vinyl copies it to the replacement. A failure kills the old object; the retry drops the conditional request headers and fetches the complete response. This call checks body readability only, not tags.

Without these calls:

- A failed header reload produces an empty 503 placeholder, expires it immediately and increments `c_placeholder`.
- A failed body-only reload kills the object and increments `c_body_read_fail`. A response already started ends short; a conditional fetch without streaming gets a 503. An ESI page can arrive without the failed include and without an error visible to the client.

In both cases, a later request misses and fetches again. Repeated failures can exhaust VCL restart or retry limits.

At startup, Hogan restores stubs from metadata without reading bodies. A damaged or unreadable body is therefore discovered on access, not necessarily during restoration. See [persistence and restart](persistence.md).

## RocksDB indexes and direct I/O

`sst_index=fixed` is the default. `sst_index=fixed` uses two-level indexes for fixed object metadata; `sst_index=binary` uses binary search for every column family; `sst_index=partitioned` uses two-level indexes for all column families. Index and filter blocks share `blockcache=` with data blocks. Changing the setting leaves existing files readable; newly written SST files use the selected layout. Measure CPU, I/O and block-cache use with your workload when choosing an index layout.

Direct reads and writes are enabled by default to avoid an additional operating-system page cache outside the configured budgets. The WAL remains buffered. On a filesystem without direct I/O support, set `direct_reads=0,direct_writes=0`; otherwise opening RocksDB fails and the child cannot start.
