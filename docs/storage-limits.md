# Object and disk limits

The RAM size in `-s hogan=...` limits resident bodies only. It does not limit how many objects accumulate on disk or how large the RocksDB directory grows. Set `objects=` and `disk=` to bound both.

Unlike [RAM eviction](memory.md#eviction-and-reloading) (which keeps the object on disk), capacity removal deletes the object from Vinyl, RAM, and RocksDB so the next request fetches from the origin.

## How capacity eviction works

Before a new fetch's body arrives, Hogan checks `objects=` and `disk=` and asks Vinyl's LRU to remove old objects if needed.

- Vinyl's LRU is approximate (updated at most once per `lru_interval`).
- Each fetch can remove at most `nuke_limit` objects (default 50).
- Removed objects stop counting toward Hogan's caps right away, even if Vinyl's expiry thread frees their disk records slightly later (`g_nuked_pending`).
- If candidates are busy or `nuke_limit` is hit, Hogan admits the new object and tracks the temporary excess (`c_cap_over`, `g_cap_over_objects`, `g_cap_over_bytes`) for later fetches to clean up.

Capacity removals count in `c_cap_nuke_objects`, `c_cap_nuke_disk`, and Vinyl's `MAIN.n_lru_nuked`. Vinyl's LRU removes objects only for these caps, not to make room in RAM. There are two exceptions: ESI data, and objects Hogan does not manage. Both are described under [Unsaved objects](#unsaved-objects-during-disk-pressure-or-shutdown).

## Limiting object count (`objects=`)

Set a positive integer, such as `objects=1000000`. This covers resident objects, disk-only stubs, and queued saves (excluding private and hit-for-miss objects). `g_objects` tracks the count even without a cap.

Use `objects=` to bound the ~460–520 bytes of RAM each disk-only stub and Vinyl hash entry consumes (see [Per-object overhead](memory.md#per-object-overhead)).

## Limiting disk use (`disk=`)

Set a target size, such as `disk=16G`. Hogan tracks allocated filesystem blocks across the whole database directory (SST files, blob files, WAL, MANIFEST, and info logs). Because RocksDB cannot bound a single compaction's output to the exact byte, `disk=` is a target with built-in reserve space rather than a hard quota.

`disk=` requires `min_blob=0`, `blob_gc=1`, and a non-zero `memtable=`. At startup, Hogan checks that the target leaves room for garbage collection and does not exceed current directory usage plus free filesystem space.

```mermaid
flowchart LR
    subgraph DiskCap["Configured disk= target (e.g. 16G)"]
        LIVE["Live data target (50%) — triggers LRU removal"]
        RES["Dynamic reserve — active compactions, memtables, queue, tag_gen"]
        FREE["Reclamation headroom — dead blobs awaiting GC"]
    end
```

### Live data target (50%)

Hogan targets **half of `disk=`** for live object records (`g_live_bytes`). The other half leaves room for obsolete blobs, pending deletes, and temporary compaction output.

New objects reserve their expected record size immediately (from `Content-Length`, or a moving average when compressed/ESI) so concurrent fetches see each other's demand. Queueing the save replaces the estimate with the exact size.

### Oversize objects

With `disk=`, the largest savable object record is the smaller of `queue=` and **1/8 of the live target**.

- If `Content-Length` is already over that limit, Hogan refuses the object up front (`c_too_big`) and Vinyl stores it in Transient with TTL capped to `shortlived`.
- If the size is known only when the fetch finishes (for example chunked or gzipped), the object stays unsaved in RAM, as described below (`c_late_too_big`).

### Physical disk checks and pausing saves

About once per second, Hogan scans allocated disk blocks (`g_disk_bytes`). It pauses saving new objects when:

- `g_disk_bytes` + writes since the scan + `g_disk_reserve` + the new object's size reaches `disk=` (`c_disk_full`, `c_late_disk_full`); or
- the filesystem has less free space than one body compaction needs (on ext4, blocks reserved for root do not count as free); or
- a directory scan fails.

Deletes, metadata updates, and bans still run while saves are paused. Saving resumes automatically once compaction and garbage collection free enough space.

### Disk reserve

`g_disk_reserve` accounts for writes RocksDB may still make after saves stop:

- One body compaction: max of 10% of the live target or `2.25 × gc_cutoff × live target`.
- All memtables (body, `meta`, `fixed`, and `tag_gen` when enabled) plus one flush.
- Current SST bytes for `meta`, `fixed`, and `tag_gen` compactions.
- `2 × queue=` (pending queue plus active batch) and a WAL safety margin.

## Unsaved objects during disk pressure or shutdown

When saves are paused (due to `disk=` pressure, write failures, or a child stop), new objects are not saved. A finished save refused for a full queue (`c_queue_full`) or whose batch copy fails also becomes evictable RAM-only content (`c_persist_fail`). Each stays in Hogan's RAM and is served from there for its own TTL, grace and keep, like any other object (`c_unsaved_kept`). It is not counted against `objects=` or `disk=`. In a tagged store its tag list counts against the RAM size. It is lost at a restart.

An unsaved object is never written to disk later: not when saves resume, and not when the queue has room again. It stays unsaved until it expires, is purged, or is evicted from RAM. After that, the next request for its URL fetches it from the origin again, and that copy is saved as usual.

A finished unsaved object has no copy on disk, so Hogan cannot move its body out of RAM and bring it back later. Fetches and delivery reloads reclaim RAM from either kind by approximate last use. A saved object loses its RAM copy of the body and is read back from disk on its next hit. An unsaved object is removed from the cache (`c_unsaved_evict`), and its next request goes to the origin. So a cold unsaved object does not stay in RAM for its whole TTL while popular saved objects are read from disk. The choice is approximate: each time, Hogan compares only the object used longest ago of each kind. An unsaved object that was purged or replaced but not yet freed gives up its body first (`c_unsaved_evict_dead`). An object that a request is still reading is never removed.

Allocations for objects that Hogan manages, saved or not, never make Vinyl's LRU remove objects to free RAM. What the LRU would remove first is mostly saved objects whose bodies are already on disk, so it would delete them without freeing RAM. When Hogan's own eviction finds no room, a new object goes to Transient storage (`c_unsaved_transient` counts the unsaved ones), and a body that cannot grow fails its fetch. Both show in `c_fail` and in Vinyl's `MAIN.n_lru_limited`, and an unsaved body also in `c_unsaved_fail`. This can happen while bodies are in use or waiting to be saved, when the bounded eviction search finds no room, or when memory allocation fails.

There are two exceptions. ESI data is tried once more with the LRU allowed to remove objects, because Vinyl panics if copying it on a 304 fails; it is small and few objects have it. Objects Hogan does not manage (private and hit-for-miss objects, and objects with a `Vary` value over 65,535 bytes) are stored the way Vinyl stores any object in RAM, so the LRU may remove objects to make room for them.

A purge of an unsaved object's URL or tag makes it stale like any other object.

If saving resumes before a fetch completes, Hogan saves the object normally (`c_unsaved_resumed`). Note that refreshing an expired object while saves are paused replaces and deletes the old saved disk copy, so a long disk-full outage gradually shrinks the saved cache.

## Forced compaction and blob garbage collection

RocksDB normally runs a body compaction after four memtable flushes. Deletes alone may not trigger that, so Hogan requests a flush of all column families plus a body compaction when:

- saving is paused for disk pressure; or
- deletes happened, no object was saved for 30 seconds, and directory use exceeds `g_live_bytes + g_disk_reserve`.

Forced requests run one at a time, starting 5 seconds apart and backing off up to 320 seconds if a pass frees less than one memtable (`c_disk_compact`, `c_disk_compact_stopped`, `g_disk_compact_gap`). If two passes in a row free too little and the gap reaches 20 seconds, each disk-full refusal evicts one LRU object (`c_cap_nuke_stuck`) to generate reclaimable space.

### Tuning `gc_cutoff=`

`gc_cutoff=` sets the fraction of oldest blob files RocksDB rewrites during a body compaction so dead files can be deleted. Higher values reclaim space sooner but rewrite more live data and require a larger reserve.

- Without `disk=`, default is `0.25`.
- With `disk=`, default is `min(0.1, 4 × memtable / (disk / 2))` (for example `0.0625` at `memtable=16M, disk=2G`, or `0.005` at `disk=26G`).
- Values above ~`0.36` are refused with `disk=` because the reserve would leave no room.
- `blob_gc=0` is diagnostic only and refused with `disk=`: without GC, one surviving long-lived object pins an entire old blob file indefinitely.

With `disk=`, RocksDB keeps 4 info logs capped at `disk ÷ 256` (clamped to `1M`–`64M`), and rolls the MANIFEST at the same size.

## Restarting with lower limits

If you restart with a lower `objects=` or `disk=` limit than the store currently holds, startup runs a newest-first scan over `meta` and `fixed` (skipping expired, tag-purged, or orphaned objects), keeps what fits, and range-deletes older records (`c_restore_capped`). Because LRU order does not survive restart, creation order is used instead.

If physical disk use is still above the new `disk=` target after startup, saving starts paused until flushes and compactions reclaim space. Hogan never raises `gc_cutoff=` automatically to force instant reclamation, because rewriting all live blobs at once could fill the disk before deleting old files.
