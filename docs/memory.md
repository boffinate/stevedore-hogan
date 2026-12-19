# Memory sizing and disk reads

The RAM size in `-s hogan=hogan,/var/lib/hogan,2G` limits **cached bodies and headers in RAM**. It is not a process memory cap. Budget additional RAM for RocksDB buffers, per-object metadata in Vinyl and Hogan, pending writes, and (when enabled) tag invalidation structures.

For a visual overview of how RAM stubs and disk reloads work, see [How Hogan works](how-hogan-works.md#ram-stubs-and-disk).

## Process memory budget

```mermaid
flowchart LR
    subgraph Process["Total vinyld process RAM"]
        BODY["Hogan RAM cap (bodies + headers)"]
        PEROBJ["Per-object overhead (~460-520 B × objects)"]
        RDB["RocksDB buffers (4.25× memtable + blockcache)"]
        TAGS["Tags (if enabled: tag_filter + reaper + tag_gen buffers)"]
        QUEUE["Save queue + active writer batch (up to ~2× queue=)"]
    end
```

### Per-object overhead

Even after Hogan evicts an object's body and headers to disk, Vinyl keeps its hash-table entry and Hogan keeps a small in-RAM stub (holding `Vary`, body length, flags, and VXID). Use [`objects=`](storage-limits.md#limiting-object-count-objects) to bound this cost.

| Component | Typical size | Lifetime | Counted in RAM cap? |
|---|---|---|---|
| Object headers and body | Depends on response | While resident in RAM | Yes |
| Resident tag digests (`tags=` only) | 16 B per distinct tag | While resident after save/check | Yes |
| Tag list of an object that is not saved (`tags=` only) | The parsed tags plus ~16 B per tag | Until object is freed | Yes |
| Vinyl hash entry (`objcore`/`objhead`) | ~408 B | Until object is freed | No |
| Hogan stub | 48–80 B | Until object is freed | No |
| Resident wrapper state | ~64 B + 80 B per body chunk | While resident in RAM | No |
| Queued save record | ~80 B | While waiting in save queue | No |
| Reaper registry (`reaper=on`) | ~17 B per tagged object | Until shard empties | No |

Common `Vary` strings are deduplicated in a fixed store dictionary (up to 4,096 strings / 1 MiB); overflow values are stored inline in the stub.

### RocksDB buffers

RocksDB holds write buffers (memtables) for each column family plus one shared `blockcache=` for data, index, and Bloom filter blocks:

- **Untagged store:** `3 × memtable` (`body`) + `2 × memtable/4` (`meta`) + `2 × memtable/4` (`fixed`) + `2 × memtable/8` (`default`) + `blockcache` = **`4.25 × memtable + blockcache`**.
- **Tagged store:** adds `2 × memtable/4` for `tag_gen` = **`4.75 × memtable + blockcache`**.

Because ordinary writes skip the WAL, each column family tends to fill its memtable before flushing. With defaults (`memtable` = RAM ÷ 8 clamped to `16M`–`256M`, `blockcache=16M`, untagged):

| Configured RAM cap | Default `memtable=` | RocksDB buffer budget (`4.25× + 16M`) |
|---|---|---|
| `128M` or less | `16M` | 84 MiB |
| `256M` | `32M` | 152 MiB |
| `2G` or more | `256M` | 1,104 MiB |

Also budget up to `2 × queue=` for queued save records and the writer's active batch. Without `disk=`, a single object larger than `queue=` can still enter an empty queue. A finished fetch whose save does not fit is not saved and does not wait for room (`c_queue_full`).

Monitor actual RocksDB memory with `g_rocksdb_memtable_bytes`, `g_rocksdb_cache_bytes`, `g_rocksdb_cache_pinned_bytes`, and `g_rocksdb_table_reader_bytes` (see [Monitoring](monitoring.md)).

### Tag memory (when `tags=` is enabled)

A tagged store adds three items outside the RAM cap:

- **Tag filter (`tag_filter=`):** Fixed 32 MiB allocation by default (`0` to disable, up to `4G`), reported by `g_tag_filter_bytes`. Never resizes at runtime.
- **Reaper registry (`reaper=on`):** About 17 bytes per live tagged object (`g_tag_registry_bytes`), plus up to 6 MiB for active purge digest tables. Set `reaper=off` to remove both.
- **Pending tag sets:** 32 KiB hash directory plus the tag lists of objects waiting to be saved (`g_tag_pending_bytes`, capped at 16 MiB). An object that will not be saved keeps its tag list until it is freed, so its list counts against the RAM cap instead.

See [Tag filter sizing](disk-tags.md#purge-history-and-the-tag-filter).

## Eviction and reloading

When the body RAM cap fills, Hogan evicts idle objects that are already saved in RocksDB. Eviction drops bodies, headers, and ESI data, leaving only the stub and Vinyl's hash entry. The next request reloads the object from disk. Objects that were not saved compete for RAM with saved ones: fetches and delivery reloads reclaim from either kind by approximate last use. A saved object loses its RAM copy of the body; an object that was not saved is removed from the cache, and its next request goes to the origin (see [Unsaved objects](storage-limits.md#unsaved-objects-during-disk-pressure-or-shutdown)). Private and hit-for-miss objects (and objects with a `Vary` value over 65,535 bytes) stay in Vinyl's simple storage and are never saved to RocksDB.

- **Full delivery reload:** Reads headers, ESI data, and body in one RocksDB `Get`, then reclaims excess RAM after releasing the reload lock. It can drop saved bodies or remove cold unsaved objects. Concurrent deliveries can temporarily exceed the RAM cap.
- **Header-only reload** (such as `obj.http` in VCL or a ban check): Reads only headers and ESI data. Because Vinyl may hold an object-head lock during this call, Hogan temporarily allocates above the RAM cap instead of evicting, and the background writer reclaims the excess (`c_overcommit`, `g_overcommit_bytes`, `c_reclaim`).
- **Ban lurker warning:** An `obj.http` ban forces the ban lurker to reload headers for evicted objects. A `req.*` ban runs at lookup time and can block concurrent requests for the same URL for one disk read.
- **Reloads under pressure:** If the bounded eviction search cannot reclaim enough RAM, a body reload keeps its temporary excess rather than truncating an active response. Fetch allocations can still fail under heavy pressure. Vinyl's LRU then removes nothing: a new object goes to Transient storage, and a body that cannot grow fails its fetch (`c_fail`, and Vinyl's `MAIN.n_lru_limited`).

## Read failures

Because Hogan restores stubs without reading bodies at startup, a corrupt or unreadable disk body is discovered when requested. Add `hogan.stale()` in `vcl_deliver` and `vcl_backend_refresh` (shown in the [README](../README.md#3-add-the-vcl-hooks)) even when tags are disabled:

- In `vcl_deliver` (after any edits to `resp.status`, `ETag`, or `Last-Modified`), `hogan.stale()` removes failed-header placeholders and pre-reads disk bodies before response headers go to the client. On failure it kills the object and returns `true` so `return (restart)` fetches a clean copy from the origin. It skips body reads for `HEAD`, bodyless statuses, zero-length objects, and `304` responses.
- In `vcl_backend_refresh`, after an origin `304`, `hogan.stale()` verifies the old disk body before Vinyl copies it. On failure it kills the old object so `return (retry)` requests a full response from the origin.

Without these calls, a failed header read serves an empty 503 placeholder (`c_placeholder`), and a failed body read cuts the client response short or silently drops an ESI include (`c_body_read_fail`).

## RocksDB tuning and direct I/O

- **`sst_index=` (`partitioned` default):** `partitioned` uses two-level indexes and ~4 KiB partitioned Bloom filters across all column families so large tombstone flushes or bottom-level `tag_gen` filters do not overflow individual `blockcache=` shards. `fixed` applies partitioning only to `fixed`; `binary` uses monolithic indexes and filters. Changing this affects new SST files; old files remain readable until compacted.
- **`flush_threads=` (`2` default, `1`–`4`):** With `1` thread, small `meta`/`fixed`/`tag_gen` flushes can stall behind a large body flush and block all writes. Two threads let small buffers flush immediately.
- **`small_memtable_div=` (`4` default, `1`–`64`):** Sets `meta`, `fixed`, and `tag_gen` write buffers to `memtable ÷ small_memtable_div`. Raising it (for example to `8`) saves RAM (`3.75 × memtable + blockcache` untagged) at the cost of more frequent small flushes.
- **`read_filter=` (`10` bits/key default, `0`–`20`):** Bloom filter bits per key for new SST files (held inside `blockcache=`). Object families omit filters on the bottom level because most lookups hit existing keys; `tag_gen` keeps filters on the bottom level too because exact checks often miss for never-purged tags.
- **`direct_reads=1` and `direct_writes=1` (defaults):** Bypass the OS page cache for SST and blob files so memory stays inside configured budgets (the WAL stays buffered). On filesystems without direct I/O support (such as some tmpfs setups), set `direct_reads=0,direct_writes=0` or RocksDB will fail to open.
