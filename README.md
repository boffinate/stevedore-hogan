# hogan

Hogan is a Vinyl stevedore that serves objects from RAM and saves every finished object to RocksDB, with bodies in a BlobDB column family. When RAM is full, idle saved objects are dropped whole, body, headers and ESI data, and only a 48 B stub stays next to Vinyl's objcore; they are read back from RocksDB when they are next needed. Objects and bans come back after a restart.

It is built as a Vinyl extension (`-E libhogan.so`) and is used with:

```
vinyld -E /path/to/libhogan.so -s hogan=hogan,/var/lib/hogan,2G[,key=value...]
```

Built-in disk tags are described in [docs/disk-tags.md](docs/disk-tags.md), including the matching VMOD, required Vinyl patch, completion contract and validation limits.

A store with `tags=` runs a background walker, with `walk=kill` unless `walk=` says otherwise. After a purge, and no sooner than 60 seconds after its last pass (with `walk=on`, one second while the purge history is more than half full and passes are retiring entries; see below), it reads every saved tag record and every tag set still waiting to be saved, and compares their tags with the purge history. It counts the stale objects it finds, and with `walk=count` and `walk=on` the history entries that no object still needs, in the `c_walk_*` counters, and logs one line per pass. A pass that ends normally logs its line as a `Debug` record, which needs `vsl_mask=+Debug` to be seen; a pass that clears nothing for a reason an operator should know about logs it as an `Error` record. With `walk=count` that is all a pass does: it kills no object, removes no history entry and writes nothing. `g_walk_last_ms`, `g_walk_last_start_us`, `g_walk_view_max_us`, `g_walk_order_max_us`, `g_walk_history_us`, `g_walk_history_held_us`, `g_walk_history_paused_us` and `c_walk_read_bytes` show what a pass costs. The next pass waits at least twenty times as long as the last one took, less the time its look at the history spent waiting for the lock that orders IDs and purges or giving way to other threads: that waiting costs the machine nothing.

With `walk=kill`, the default, the passes also remove the purged objects they find, in the background, the way a purge removes an object. Each one gives back its RAM and disk space and its place under `objects=` and `disk=` once no client is reading it, instead of waiting for a stale hit, expiry or cap eviction. The purge history is not changed, and a pass does not look at it beyond the hold that starts the pass: it would remove nothing, and in a store purged for a long time the look takes the lock that orders IDs and purges hundreds of times, each time behind purges and fetch starts. So `c_walk_would_retire`, `c_walk_held_fetch` and the `g_walk_history_*` and `g_walk_order_max_us` gauges stay at 0. A pass pauses its kills while the writer or Vinyl's expiry thread has a long backlog (`c_walk_kill_wait`), and gives up, keeping the kills already made, when the writer is failing or after 30 seconds of pauses (`c_walk_stopped`). `c_walk_killed` counts the objects killed. With `walk=off` there is no walker, and a purged object stays until a stale hit, expiry or cap eviction removes it.

With `walk=on`, the passes also retire the history entries that no object needs any more: they remove them from the purge history on disk and in RAM, so the history stays small and less often reaches its limit, where the oldest entries are trimmed and every object older than the trim counts as purged. An entry goes only when the pass saw every saved record and every tag set waiting to be saved, found no object that still carries the tag from before the purge, the purge came before the pass began, no fetch that started before the purge is still running, and the entry is not the newest one, which start-up needs. Before it removes anything, a pass waits until the writer has written everything that was queued when the pass began, including the deletes of objects freed by then, and syncs RocksDB's write-ahead log, so that no deleted record can come back after a crash once its entry is gone. Anything that stops the pass short (the store closing, a failing writer, a failed sync or write, an uncertain history, or 30 seconds of waiting in all) removes nothing further. An entry held back only by a running fetch is tried again once a second, without a new scan, until the fetch is over or the next pass begins. A pass that retired anything is followed by one more after the usual gap, even with no purge in between: removing entries can move one past the point the pass had reached, and the next pass picks it up. While the history is more than half full, the next pass comes within a second instead of 60, so that retirement makes room before the history reaches its limit: the first pass after it passes half full, and after that only while the pass before retired something, since a pass that retires nothing shows that hurrying cannot make room. `c_walk_retired` counts the entries removed, `c_walk_retired_late` those removed by the retry. The pass looks at the history in short holds of the lock that orders IDs and purges, removes at most 512 entries in each, and after a hold that a fetch or a purge waited for, pauses three times as long as the hold, so that no fetch or purge waits much longer than one hold; `g_walk_order_max_us` is the longest hold of the last pass. If a purge grows the history table while a pass looks at it, the look begins again from the start. At the end of its look a pass rebuilds the table smaller once it is less than an eighth full, so that the table's memory follows the history down as well as up.

The [production-readiness contract](docs/production-readiness.md) defines the qualified startup/replay handoff, failure policy and qualification evidence. The [exact store verifier](docs/cleanup-verifier.md) distinguishes invalidated primaries from physical storage observations.

## Options

| Option | Default | Meaning |
|---|---|---|
| `memtable=<bytes>` | RAM/8, at least 16M and at most 256M | Body write buffer, up to three of them. The meta and fixed column families get an eighth of it each, up to two. |
| `blockcache=<bytes>` | 16M | RocksDB block cache, one LRU shared by every column family. It holds data blocks of the `meta`, `fixed` and `body` SST files, and their index and filter blocks too. Hogan sets no blob cache, so blob reads do not go through it. |
| `sst_index=binary\|fixed\|partitioned` | binary | RocksDB SST index layout. `fixed` uses two-level indexes only for fixed records; `partitioned` uses them for every column family. All share the `blockcache=` budget. Existing SST files remain readable when changing this setting; new files use the chosen layout. |
| `min_blob=<bytes>` | 0 | Smallest body column family value stored as a blob. The value is the attribute block (56 bytes, plus the headers and any ESI data) followed by the body. Refused above 0 with `disk=`: a body kept in an SST file is rewritten by every compaction of its level, so one body compaction could rewrite up to all live bytes, more than the reserve allows for. |
| `tags=<header>` | off | Enable exact, case-sensitive disk tags from this stored response header. Requires `hogan.begin_fetch()`, `hogan.stale()` in hit and deliver, and the patched Vinyl publication hook; see [disk tags](docs/disk-tags.md). |
| `tag_history=<n>` | `objects=`, or 1,048,576 when off | Maximum retained purge generations. A purge that finds the history full drops its oldest entries, down to the limit less 4,096, or less a quarter of a limit under 16,384, so the history stays within that many entries of its limit. Trimming raises a durable floor which also invalidates unrelated older objects. The table in RAM is sized for what it holds, from 24 KiB up to 32 bytes an entry at this limit (33.6 MB at 1,048,576). |
| `readiness=legacy\|required` | legacy | `required` starts a tagged store unready until a controller completes invalidation replay or an empty rebuild and asserts its previously observed child incarnation from `vcl_init`. Legacy is outside the qualified production profile. |
| `walk=off\|count\|kill\|on` | kill with `tags=`, off without | `off` runs no walker. `count` runs the background walker in a store with `tags=` (see above): passes that count stale objects and unneeded history entries and change nothing. `kill` runs passes that remove the purged objects they find and do not look at the purge history. `on` does both, and also retires the history entries no object needs. `count`, `kill` or `on` without `tags=` is refused. |
| `sync=0\|1` | 0 | fsync the WAL on every batch. |
| `direct_reads=0\|1` | 1 | Open SST and blob files for reading with O_DIRECT. It is on by default because buffered reads make the page cache a second cache outside the RAM size, so the RAM size no longer describes the memory hogan uses. Fellow reads with direct I/O too, and every 3M-object benchmark ran with direct reads. The cost: when the whole data set fits in the page cache, buffered reads are faster. At 100k objects and a 256M RAM size, buffered reads gave 117,214 warm-hit RPS against 111,662, and 21,963 mixed-read RPS against 20,459. |
| `direct_writes=0\|1` | 1 | Write the SST and blob files of flushes and compactions with O_DIRECT, bypassing the page cache. The WAL stays buffered. It is on by default because buffered writes filled about 12 GiB of page cache after a fill of 3M objects, and direct writes cost nothing measurable in throughput, CPU or latency. |
| `blob_gc=0\|1` | 1 | Blob garbage collection. With 0, the bodies of deleted and replaced objects are never reclaimed and the database only grows, so it is for diagnosis, not for production. Refused with `disk=`. |
| `gc_cutoff=<fraction>` | 0.25; with `disk=`, 4 × `memtable=` ÷ (`disk=` ÷ 2), at most 0.1 | Blob garbage collection age cutoff: a compaction moves the live bodies out of this share of the oldest blob files. See "Blob garbage collection" below. Refused with `blob_gc=0`. |
| `objects=<n>` | off | Target for the number of objects hogan serves, in RAM and on disk together. See "Caps" below. |
| `disk=<bytes>` | off | Target for the space the database directory takes. Hogan refuses to start with a `disk=` too small to leave any room for garbage, and names the smallest it accepts. Refused with `min_blob=` above 0, `memtable=0` or `blob_gc=0`, and when it is larger than the database's current size plus the filesystem's free space. See "Caps" below. |
| `queue=<bytes>` | min(64M, RAM/8) | Most bytes of saves waiting for the writer, counting each save's records: body, headers and metadata. A finished fetch waits for room beyond it. With `disk=`, also the largest object saved. |
| `linger=<µs>` | 1000 | How long the writer lets a short batch fill, from the arrival of its first record. 0 turns it off. |
| `test_read_fail=<n>` | off | Test builds (`HOGAN_DEBUG=1`) only: the *n*th RocksDB read of a reload, counted from 1, fails as if RocksDB had returned an error. |
| `test_tag_gen_gate=<path>` | off | Test builds only: hold the generation writer before sync while the file exists, then have a second thread verify the publication mutex is still held. |
| `test_tag_history_min=<slots>` | 1024 | Test builds only: the purge history table's smallest size, 4 to 1,024 slots, so that a few purges rebuild it larger and a pass that retires most of it rebuilds it smaller. The rules for growing and shrinking are unchanged. The walker suite (`scripts/docker-test.sh` with `HOGAN_WALK_SUITE`) starts every table at 4 slots unless a store sets this. |
| `test_tag_trim=<n>` | off | Test builds only: a trim takes the history down to its limit less *n* entries instead of less 4,096 or a quarter of the limit; at most the limit less one. |
| `test_tag_gen_fail=<path>` | off | Test builds only: fail a generation batch before the RocksDB write, without publishing history. |
| `test_tag_gen_ambiguous=<path>` | off | Test builds only: while `<path>` exists, report an ambiguous outcome after RocksDB accepts the batch; while `<path>.before` exists, report the same error without committing. Both fence cached service. |
| `test_tag_save_fail=<path>` | off | Test builds only: while the file exists, fail tagged saves after their primary records and ID reservation enter the batch, exercising rollback. |
| `test_tag_read_fail=<n>` | off | Test builds only: fail the *n*th fixed tag-record read made by `hogan.stale()`. |
| `test_tag_record_corrupt=<path>` | off | Test builds only: while the file exists, make `hogan.stale()` reject its fixed tag record as malformed. |
| `test_tag_record_missing=<path>` | off | Test builds only: while the file exists, make `hogan.stale()` reject its fixed tag record as missing. |
| `test_write_fail=<path>` | off | Test builds only: while the file exists, every batch write fails as if RocksDB had returned an error. |
| `test_ban_fail=<path>` | off | Test builds only: while the file exists, the key of every new ban fails to be written, as if RocksDB had returned an error. Vinyl then exports its whole ban list. |
| `test_export_delay=<µs>` | off | Test builds only: sleep this long at the start of every ban list export, after Vinyl has taken its snapshot of the list. |
| `test_meta_delay=<µs>` | off | Test builds only: sleep this long in a TTL or ban event that changes the saved metadata, between its first check and the second one it makes before queueing. |
| `test_load_gate=<path>` | off | Test builds only: while the file exists, the loader waits before each saved object after the first. `<path>.held` is created when it starts waiting. An orderly stop releases this test wait. |
| `test_walk_now=<path>` | off | Test builds only: the walker makes no timed passes. Each time the file appears it removes it, makes one pass and creates `<path>.done` once the pass's counters are published. Needs `walk=count`, `walk=kill` or `walk=on`. |
| `test_walk_gate=<dir>` | off | Test builds only: a walker pass waits at the pause point `snapshot` (in the start's hold of the tag order lock, just after the snapshot is taken), `started` (after that hold), `kill` and `kill.<n>` (before every kill, and before the *n*th, counted from 1) `scanned` (after the scan), and with `walk=on` `synced` (after the write-ahead log sync), `written` (after a removal of history entries is written and before it is applied in RAM, with the tag change and order locks held, so that no purge can run meanwhile) or `retired` (after it is applied), while `<dir>/<point>` exists, and creates `<dir>/<point>.held` when it starts waiting. A stop ends the wait. Needs `walk=count`, `walk=kill` or `walk=on`. |
| `test_walk_set_max=<n>` | 65536 | Test builds only: the most tags a walker pass can find still carried before it clears nothing. |
| `test_walk_interval=<ms>` | 60000 | Test builds only: the shortest gap between walker passes. |
| `test_walk_nokill=1` | off | Test builds only: a `walk=kill` or `walk=on` pass looks up the objects it finds stale but kills none and never pauses. |
| `test_walk_record_corrupt=<path>` | off | Test builds only: while the file exists, the walker cannot decode any tag record it reads, so its pass clears nothing. |
| `test_walk_iter_fail=<n>` | off | Test builds only: a walker scan fails after its *n*th record, as if RocksDB had returned a read error. |
| `test_walk_queued_max=<n>` | 4096 | Test builds only: the most stale objects found in tag sets waiting to be saved that one pass kills; the rest are counted in `c_walk_queued_left`. |
| `test_walk_backlog=<n>` | 4096 | Test builds only: a `walk=kill` or `walk=on` pass pauses its kills while more than *n* records wait for the writer or more than *n* objects wait for the expiry thread. Needs `walk=kill` or `walk=on`. |
| `test_walk_kill_id=<path>` | off | Test builds only: each pass also tries to kill the object IDs listed in the file, one decimal ID per line, up to 16. Needs `walk=kill` or `walk=on`. |
| `test_walk_wait=<ms>` | 30000 | Test builds only: how long a pass may pause its kills and wait for its fence in all before it gives up. Needs `walk=count`, `walk=kill` or `walk=on`. |
| `test_walk_sync_fail=<path>` | off | Test builds only: while the file exists, a `walk=on` pass treats its sync of the write-ahead log as failed without making it. Needs `walk=on`. |
| `test_walk_retire_fail=<path>` | off | Test builds only: while the file exists, a `walk=on` pass treats its write that removes history entries as failed without making it. Needs `walk=on`. |
| `test_stale_gate=<path>` | off | Test builds only: while the file exists, `hogan.stale()` waits after it has taken its reference on the object and before it reads the purge history. `<path>.held` is created when one starts waiting. |
| `test_free_gate=<path>` | off | Test builds only: while the file exists, the final free of an object waits after it has queued the delete of its records and before it drops its tag set waiting to be saved. `<path>.held` is created when one starts waiting. |
| `test_write_step=<path>` | off | Test builds only: while `<path>.on` exists, every batch write waits until `<path>` exists and removes it, so that a test lets batches through one at a time. `<path>.held` exists while one waits. A stop ends the wait. |
| `test_insert_gate=<path>` | off | Test builds only: while the file exists, a new object waits at its expiry insert, after it is published and before the walker can find it. `<path>.held` is created when one starts waiting. |
| `test_save_gate=<path>` | off | Test builds only: while the file exists, the writer's copy of a new object waits between reading the object's ban and taking its metadata lock. `<path>.held` is created when a copy starts waiting. |
| `test_nofile=<n>` | off | Test builds only: set the open file limit to *n* (at least 64) instead of raising it. |
| `test_write_gate=<path>` | off | Test builds only: while the file exists, every batch write waits before it is made, so the queue fills. `<path>.held` is created when a write starts waiting. |
| `test_free_delay=<µs>` | off | Test builds only: sleep this long in every free of an object. Frees mostly run on Vinyl's expiry thread, so this holds it back. |
| `test_compact_idle=<s>` | 30 | Test builds only: how long no object must have been saved before deletes alone ask for a flush and compaction (see "Freeing space after deletes"). |

A filesystem without O_DIRECT, such as ramfs, or tmpfs on older kernels, needs `direct_reads=0,direct_writes=0`. With either of them on, RocksDB refuses to open the database and vinyld does not start; the error names the options that are on.

The memtable default scales with the RAM size: 2G gets 256M, 256M gets 32M, and anything up to 128M gets 16M. An explicit `memtable=` wins.

### Memory outside the RAM size

The RAM size covers bodies and object headers only. RocksDB's write buffers and block cache come on top, up to:

```
3 × memtable + 2 × memtable/8 + 2 × memtable/8 + blockcache = 3.5 × memtable + blockcache
```

With tags enabled, the generation history adds up to another quarter of a memtable in write buffers. The purge-history table and a trim's temporary lists, at most 48 bytes for each entry it drops (under 200 KB), also sit outside the resident budget; their gauges report allocated and peak bytes. The table starts at 1,024 slots of 24 bytes and is rebuilt at twice the size when three quarters full, up to the size for `tag_history=` entries; with `walk=on` the walker rebuilds it smaller once it is less than an eighth full, and a restart loads it at the size the history needs. `c_tag_history_rebuild` counts the rebuilds while running. While a table is copied both are allocated, which `g_tag_history_peak_bytes` shows. Pending tags add a fixed 4,096-head directory (32 KiB on 64-bit builds) only in stores with tags enabled, plus the live membership nodes and decoded tag sets. `g_tag_pending_bytes` counts those live allocations and returns to zero after they drain; the directory remains allocated. These and the optional object registry are described in [disk tags](docs/disk-tags.md).

At the defaults without tags that is 912M at 2G, 128M at 256M and 72M at 128M or less. The batch the writer is building (up to the queue size in body copies) and Vinyl's own memory come on top of that. The write buffers hold recently saved bodies, which is why the memtable default scales with the RAM size: a fixed 256M next to a 256M budget would serve much of the traffic meant to come from disk out of the memtable.

### Per-object memory

Sizes are jemalloc chunks:

| What | Per object | When | Counted in the RAM size |
|---|---|---|---|
| Object headers (`struct object`, 128 B, plus the stored headers) | about 304 B charged, a 320 B chunk, with typical headers | while the object is in RAM | yes |
| `struct hogan_st` (80 B), one per allocation | 80 B chunk | one for the headers and one per body chunk, while they are in RAM | no |
| `struct hogan_obj` (48 B, plus inline Vary fallback) | 48 B chunk when Vary is shared; 80 B with an inline 27-byte Vary string | always | no |
| `struct hogan_res` (48 B) | 48 B chunk | while the object is in RAM | no |
| Save record (`struct hogan_rec`, 120 B) | 128 B chunk | while the save is queued | no |
| Vinyl core: objcore (168 B), objhead (112 B) and the rest | about 408 B | always | no |

### Eviction

Eviction drops the whole object: the body, `struct object` with its headers, and the ESI data. What stays is the objcore and `struct hogan_obj` (the stub, 48 B plus any inline Vary fallback). A no-Vary stub and a stub using a shared Vary entry occupy a 48 B jemalloc chunk. Exact Vary strings are shared through a bounded store dictionary; high-cardinality values fall back to inline bytes. Vinyl's own object structures and the optional tag registry add separate costs. These allocations are outside the RAM size. The loader restores stubs without resident wrappers or bodies; the first delivery allocates the resident state. See [disk tags](docs/disk-tags.md) for dictionary and tag accounting.

The stub answers everything Vinyl asks without a request: the VXID, Vary, body length and object flags (see below). Lookups match Vary against it, and the expiry thread, purges and frees never read the disk. Anything else reads the object back from RocksDB in one Get:

- A delivery (a hit, or a stale object whose body is copied after a backend 304) reads the headers, ESI data and body together, and may drop other objects to make room.
- A read of a header without the body, such as `obj.http` in `vcl_hit`, an `obj.http` or `obj.status` ban checked by the lurker or at lookup, or the headers of a stale object for a conditional fetch, reads the headers and ESI data only. These reads may hold the objhead lock, and Vinyl's callers cannot handle a failure, so they never drop anything and never fail for lack of room. They go over the RAM size instead (`c_overcommit`, `g_overcommit_bytes`), and the object goes to the front of the eviction list. The writer thread then drops objects until RAM is back within the RAM size (`c_reclaim`), so the RAM size is a soft limit while bans are being checked. An object read back this way keeps its headers in RAM; a later delivery reads only its body.

An `obj.http` ban therefore makes the lurker read every evicted object once, and a ban the lurker cannot evaluate (one using `req.*`) makes each lookup read the matching object's headers under the objhead lock, which blocks other lookups of the same URL for one disk read.

If a read fails, hogan cannot leave the object a stub, because Vinyl has no failure path for attribute reads. It turns the object into a placeholder instead: a 503 with no headers and a length of 0, which it expires at once (`c_placeholder`). The request whose read failed, if it was a hit, would get that 503 with `Content-Length: 0`, never another object's headers or body, and the next request is a miss.

An object whose headers were read back alone has its body still on disk. A delivery reads that body while it sends the response, after the headers have gone out, and a stale object's body is copied after a backend 304 once the new object may already be streaming. If that read fails, the object is killed (`c_body_read_fail`), so the next request misses and fetches it again, but the response already started ends short: the client gets the headers, no body, and a closed connection. For a conditional fetch without streaming it gets a 503.

To give those requests a fresh response instead, call `hogan.stale()` in `vcl_deliver` and restart when it returns true, and in `vcl_backend_refresh` and retry when it returns true, with or without `tags=` (the import line is in [disk tags](docs/disk-tags.md)):

```vcl
sub vcl_deliver {
    if (hogan.stale()) { return (restart); }
}

sub vcl_backend_refresh {
    if (hogan.stale()) { return (retry); }
}
```

In `vcl_deliver`, `hogan.stale()` returns true for a placeholder and removes it, so the restarted request misses and fetches from the backend. For an object whose body is on disk it also reads the body there, before any header is sent, when the response will carry one; if the read fails it kills the object and returns true. It does not read the body for HEAD, for a status without a body, for an empty object, or for a request that will be answered 304. It decides that from the request and the response as they are when it is called, so call it after VCL has changed `resp.status`, `ETag` or `Last-Modified`. The call in `vcl_deliver` is the one that matters: a delivery reads the object after `vcl_hit` has run. A call in `vcl_hit` only catches a read that failed during the lookup. An ESI include runs `vcl_deliver` too, and its restart fetches the include again, inside the page.

In `vcl_backend_refresh`, after a backend 304, `hogan.stale()` reads the stale object's body before Vinyl copies it. If the read fails it kills the stale object and returns true. Vinyl drops the conditional headers on the retry for a stale object that is dying, so the retry fetches the whole object. Nothing else is checked there; how a 304 is treated for tags is unchanged.

VCL without these calls delivers the 503 for a placeholder, and gives one truncated response, or one 503 for a conditional fetch without streaming, per body that cannot be read; the request after it fetches the object again. An ESI include whose body cannot be read is left out of the page, which otherwise arrives complete, with nothing to tell the client; the next page fetches the include again.

At startup the loader brings every saved object back as a stub, from its `meta` and `fixed` records alone, with no read of the `body` column family. Nothing is charged to the RAM size, so restart time follows the number of objects, not the volume of bodies. The first delivery or attribute read reads the object back as above. A `body` record that cannot be read is found then, and the object becomes a placeholder, rather than being dropped at startup.

### Attributes kept in the stub

`struct hogan_obj` also keeps copies of four attributes: VXID, Vary, the body length and the object flags. Vinyl reads these without asking for the body, and the expiry thread reads the VXID with no lock at all, so hogan serves them from its own copy rather than from the headers. Private and hit-for-miss objects get no `struct hogan_obj`, are never saved, and are served entirely by Vinyl's simple storage methods. The same happens to an object whose Vary string is longer than 65535 bytes or whose `struct hogan_obj` cannot be allocated.

### Body reloads over the RAM size

An object read back from disk for a delivery is allocated even when dropping other objects cannot make room for it, because Vinyl has already sent the response headers and a failure would truncate the response. That happens when every object in RAM is still waiting to be saved or being delivered, or when other allocations keep taking the room that was freed. Such a reload goes over the RAM size by its size and counts in `c_overcommit`. `g_overcommit_bytes` shows how far RAM is currently over the RAM size. While it is above 0, every allocation drops enough objects to cover the overshoot as well as itself, and frees reduce it too. The overshoot is about the objects being delivered at the time. Ordinary fetch allocations still fail when RAM is full, and Vinyl then LRU-nukes objects.

Attribute reads without the body always go over the RAM size, and the writer thread wins the overshoot back as described above, also when no fetch follows.

## Caps: `objects=` and `disk=`

Both are off by default. Without them hogan keeps every object until it expires or is purged, so the number of objects grows without a limit, and with it the memory outside the RAM size and the space on disk.

### How objects are removed

When a cap needs room, hogan removes whole objects through Vinyl's LRU nuke, least recently used first. It does this when a new object is created, in the fetch, before the body arrives. Removing an object frees its objcore, its stub, any body in RAM, and its records on disk, which the writer deletes. Vinyl's LRU order is approximate: an object moves to the back only when it was last moved more than `lru_interval` ago.

- One fetch nukes at most `nuke_limit` objects (Vinyl's parameter, default 50), counting the nukes Vinyl makes for RAM.
- A nuked object stops counting against the caps at once, but the expiry thread frees it later. `g_nuked_pending` shows how many are waiting.
- When nothing can be nuked, because every candidate is in use or the fetch has used up its `nuke_limit`, the new object is still created and `c_cap_over` counts it. Failing the fetch would turn a cache full of busy objects into errors for clients. Later new objects remove the overshoot as well as making their own room. A cache that gets no new objects stays over; `g_cap_over_objects` and `g_cap_over_bytes` show by how much.
- Cap nukes count in Vinyl's `MAIN.n_lru_nuked` along with the nukes for RAM. `c_cap_nuke_objects` and `c_cap_nuke_disk` count the cap nukes, so `n_lru_nuked` minus those two is the nukes for RAM, which mean the RAM size is too small for the objects in use.

### `objects=`

`objects=` is a target for the number of objects: those in RAM, stubs, and those waiting to be saved. Private and hit-for-miss objects never reach hogan's storage and are not counted. `g_objects` is the count, kept with or without the cap.

It is a count, not bytes, because most of an object's memory belongs to Vinyl, which hogan cannot measure. To turn a memory budget into a count, use the per-object figures above: about 504 B for an object that is only on disk, or 520 to 536 B with a typical Vary. A hogan container with 3M objects held about 1.7 GiB, so a 1 GiB server holds about 1.5M objects whatever the disk size. On top of `objects=` times the per-object figure come:

- objects already nuked that the expiry thread has not freed yet (`g_nuked_pending`);
- new objects created while nothing could be nuked (`g_cap_over_objects`), which stay until later new objects remove them, so a quiet cache can stay over its cap after a burst;
- the RAM size, RocksDB's write buffers and block cache (see "Memory outside the RAM size"), and Vinyl's own fixed memory.

### `disk=`

`disk=` is a target for the space the database directory takes: SST files, blob files, the WAL, the MANIFEST and RocksDB's info logs. It is not a guarantee. Nothing in RocksDB bounds the output of a single compaction in bytes, so hogan keeps headroom instead, sized from its settings and from compaction sizes measured under churn. In load tests at `disk=2G` and `disk=9G` the directory never passed 0.75 of `disk=`, and the directory plus the reserve never passed 0.89 of it, so saves never stopped. On a tmpfs of exactly `disk=` bytes, at a `disk=` too small to keep saving, the filesystem never filled.

Deleting an object does not free its space at once. Its SST entries go at the next compaction, and its body only when blob garbage collection rewrites its blob file. So `disk=` is kept with two separate limits.

**Live bytes, kept by nuking.** Live bytes (`g_live_bytes`) are hogan's count of the key and value bytes of its objects' records in the three column families. Hogan keeps them at or under half of `disk=`, called the live target below. The other half is room for garbage not yet collected and for compaction output.

- A new object counts its expected size at once, so concurrent fetches see each other's room. The expected size is the Content-Length when the response has one (Vinyl removes it when gzip, gunzip or ESI change the length), and otherwise a running average of recent saves.
- When the save is queued, the real size replaces the expected one. The queue's own limit, `queue=`, bounds how many bytes are counted before they are written.
- An object stops counting when it is nuked, when it is freed, or when it turns out not to be saved. An object created while saves are stopped never counts, unless saves have resumed by the end of its fetch and it is saved after all (`c_unsaved_resumed`).
- A new object that takes live bytes over the live target nukes until they are back under. A cache that is filling, or one emptied by expiry and purges, nukes nothing.

**Objects too big to keep.** An object whose records would take more than an eighth of the live target, or more than `queue=`, whichever is smaller, is not saved, and `c_too_big` counts it. The eighth is there because one object could otherwise push out much of the cache. The `queue=` bound keeps every save in flight inside the reserve, which allows for two `queue=` of them: an object larger than `queue=` would go into the queue alone, and a second could follow while the first is written. So raising `queue=` raises the largest object saved with `disk=`, and the reserve grows with it. With a Content-Length this is known before the object is created, and hogan refuses it: Vinyl stores it in Transient storage with its TTL cut to `shortlived`. Without one, it is found too big when the fetch ends (`c_late_too_big`), and it stays in hogan's RAM unsaved (see "Objects hogan does not save" below).

**Physical bytes, kept by stopping saves.** About once a second hogan adds up the blocks allocated to the files in the directory (`g_disk_bytes`), not their sizes, because RocksDB preallocates the WAL and the MANIFEST. When that figure, plus what the writer has written since, plus a reserve (`g_disk_reserve`), plus the new object's own size, reaches `disk=`, new objects are not saved (`c_disk_full`), and an object whose fetch was under way when saves stopped is not saved either (`c_late_disk_full`). Both stay in hogan's RAM unsaved (see "Objects hogan does not save" below). A fetch that had to wait for room in the queue checks again once it has room, so saves parked behind a slow writer are not all queued after saves stopped. Saving resumes when the directory shrinks again. The aim is that RocksDB never runs out of space, because that leaves it refusing writes until it is reopened. If the directory, or a file in it, cannot be read, hogan logs it once and treats the disk as full, so saves stop until a scan succeeds; `g_disk_bytes` keeps the last figure read.

Saves also stop while the filesystem has less free space than one body compaction needs (the first item of the reserve below), whatever the directory holds. This covers a filesystem shared with other files. Hogan then asks for flushes only, at the same backed-off gap as the compactions below, since RocksDB could not finish a compaction; a flush can let RocksDB drop WAL files. Hogan logs the shortage at most once a minute, and logs when it ends. Hogan refuses to start with a `disk=` larger than the database's current size plus the filesystem's free space, and names the largest that fits. On ext4 the free space leaves out the blocks kept for root, so a `disk=` close to the filesystem's size may be refused.

An object refused for its own size, with the scan still under the line, counts as saves stopped too, for the compaction requests and the last resort below.

**Objects hogan does not save.** Objects created while saves are stopped, and objects found unsaved when their fetch ends, stay in hogan's RAM within a budget. They need one because hogan's own eviction only drops bodies already on disk, so it cannot drop them, and as new objects they sit at the young end of Vinyl's LRU. If they filled RAM, a fetch that needs RAM would fail after Vinyl nuked for room from the old end, which is all stubs: each nuke would delete a saved object and free no RAM.

- **The keep budget,** an eighth of the RAM size. When the fetch ends, an object not saved is kept, with its TTL cut to `shortlived` (10 s by default) from then and no grace or keep, while the finished objects not saved (`g_unsaved_bytes`) stay within the budget (`c_unsaved_kept`). Otherwise, or if it has already expired, it is expired at once (`c_unsaved_expired`), so only requests that arrived during its fetch share it. Objects being delivered when they expire are freed when the delivery ends.
- **The hard limit,** a quarter of the RAM size. An object created while saves are stopped holds a reservation from its creation to the end of its fetch (`g_unsaved_fetch_bytes`): its Content-Length, or else the average size of recent saves, at least one chunk, and it grows with the body. A new object that would take the finished objects and the reservations together past the hard limit goes to Transient storage with its TTL cut to `shortlived`, as Vinyl does for any refusal (`c_unsaved_transient`). A body that would grow past it fails its fetch (`c_unsaved_fail`). This hits bodies without a Content-Length, which includes every response that gzip, gunzip or ESI change: such a body is admitted on an estimate, and while saves are stopped it can only fail, never push out saved objects. How much chunked body the hard limit holds in flight is a quarter of the RAM size less what finished objects not saved hold: at RAM 512m, about 40 bodies of 3 MB. In a test at that size, with saves stopped and about 64 chunked bodies of 2 to 4 MB in flight at once, 15 fetches of 768 failed. ESI data, which Vinyl adds at the end of the fetch or copies from the old object on a 304, is charged to the reservation but never refused: it may take the reservations past the hard limit by its size.
- **No nukes.** Hogan lets Vinyl nuke nothing for the storage of an object created while saves are stopped, except its ESI data, as a last resort: such an allocation evicts saved bodies or fails. A 304 copies the old object's ESI data and Vinyl cannot fail that copy, and ESI data is small. Vinyl counts each refusal in `MAIN.n_lru_limited` and logs "LRU reached nuke_limit". An object created while saves ran and found unsaved only at the end allocated as an object to save, and joins the budget then, with its real size.
- **Saves resumed.** An object created while saves were stopped is saved if saves have resumed by the end of its fetch (`c_unsaved_resumed`).
- **What is bounded.** Objects created during a stop stay within the hard limit, apart from their ESI data. Objects found unsaved at the end can take `g_unsaved_bytes` past it until they are freed, and then new objects go to Transient storage and finished ones expire at once. `g_unsaved_peak` is the highest the two gauges reached together. Transient storage has no size limit unless you give it one, and it still holds objects too big to save that have a Content-Length, fallbacks over the hard limit, and passes. With slow origins or slow clients, objects stay in flight longer, so the hard limit is reached sooner.
- **Accounting.** `c_disk_full` plus `c_unsaved_at_end` (objects created while saves ran and found unsaved at the end) equals `c_unsaved_kept`, `c_unsaved_expired`, `c_unsaved_resumed`, `c_unsaved_transient` and `c_unsaved_dropped` together; the last counts objects created during a stop whose fetch failed or was abandoned. Both gauges are back to 0 once those objects are freed.

With the default `queue=`, the keep budget is at least the largest object saved with `disk=`, so any object small enough to save can be kept. With `queue=` above an eighth of the RAM size, the largest objects created during a stop always expire at once. None of these objects count in `g_objects` or `g_live_bytes`, or are restored after a restart.

A refresh or a revalidation of a saved object makes a new object too, so while saves are stopped it stays in RAM unsaved, or expires at once, and it replaces the saved copy, which is deleted: a long stop shrinks the saved cache.

The reserve covers what RocksDB can still write after hogan stops saving:

- one body compaction: 2.25 × `gc_cutoff=` × the live target, and at least a tenth of the live target. The largest body compactions measured under churn were 0.36, 0.41 and 0.544 × live bytes in three runs at a cutoff of 0.25, 0.048 at 0.0625 and 0.017 at 0.02. Only one, because body compactions cannot run in parallel: every L0 file of the body column family spans the whole key range, with new ids at the top and deletes at the bottom;
- one memtable flush;
- compactions of the meta, fixed and tag_gen column families: their SST files as they stand, since a compaction cannot write more than the files it reads. The tag record in fixed grows with the number of tags, so a fixed figure per object would undercount a store with tags;
- every memtable: three of `memtable=` and four of an eighth of it;
- twice `queue=`: the queue, and the batch being written;
- the WAL: 10 × `memtable=`. Its limit is 4 × `memtable=`, but RocksDB preallocates each WAL file ahead of what it writes, and under churn at a 16M memtable the WAL took 152 to 155 MB on disk while about 68 MB had been written.

At RAM 128m (16M memtable, 16M queue) the part of the reserve that depends only on the settings is 264 MiB, before the body compaction and the column family compactions.

Deletes, metadata updates and bans are written however full the disk is: they record what Vinyl has already done, so hogan cannot refuse them. Each purged object writes about 100 bytes; the fixed part of the reserve absorbs them.

An empty database takes the 4 MiB that the MANIFEST preallocates, the WAL's preallocation, and about 100K of small files. The WAL preallocates 1.1 × the largest write buffer, at most 4 × `memtable=`; the default column family keeps RocksDB's 64M write buffer, so this measured 256K at `memtable=64K`, 2M at 512K, 64M at 16M and 282M at 256M.

A full cache with no garbage at all takes more than live bytes in the directory: the blob files, plus the SST files and the WAL beside them. Under churn at 2G this was up to 1.17 × live bytes, and at 768M, with the WAL held by meta records not yet flushed, 1.20.

Hogan refuses to start when a full cache (1.17 × the live target), the reserve for an empty cache and an empty database reach `disk=`, because saves would then stop as soon as the cache filled, with no garbage for a compaction to free; the error says how the figure is made up and names the smallest `disk=` it accepts, about 1099M at RAM 128m. The WAL is in the 1.17, in the empty database and in the reserve, so it is counted more than once; that margin is kept because 1.17 was measured with 200 KB objects, and a cache of small objects has more SST bytes per live byte. That is a floor, not a size to run at. Under churn the directory holds 1.1 to 1.5 times live bytes (more just after a fill), and saves stop when the directory and the reserve reach `disk=`. The smallest size tested under load at which saves never stopped is `disk=2G` at RAM 128m, where the directory plus this reserve peaked at about 0.93 of `disk=`. Between the floor and about 2G, expect saves to stop under churn.

**Freeing space after deletes.** RocksDB compacts the body column family after four memtable flushes, and deletes alone barely fill a memtable. After a burst of expiries or purges, nothing would be compacted and the space would stay taken. So hogan flushes every column family, so that the WAL files can go, and asks RocksDB to compact all of the body column family, which also runs blob garbage collection over the oldest blob files (`c_disk_compact`), in two cases:

- While saves are stopped. The bottom level is compacted even if the flush wrote nothing, so that each request frees some garbage.
- While saves go on, only when deletes have nothing behind them: objects have been deleted since the last request (the loader's deletes at startup count), no object has been saved for 30 s, the last request was at least 30 s ago, and the directory holds more than live bytes plus the reserve. While objects are being saved, RocksDB's own compactions free the space. A full cache under churn stays over the live target plus the reserve, so asking whenever the directory was over that would rewrite the body column family every few seconds. The line is live bytes rather than the live target because a purge empties the cache without shrinking the directory.

There is one request at a time, at least 5 s apart. While saves stay stopped and each forced request frees less than a memtable, the gap doubles, up to 320 s, because the garbage left is in blob files younger than the cutoff and each request rewrites the same live bodies; it is back to 5 s once a request frees more or saves resume (`g_disk_compact_gap`).

**The last resort.** While saves are stopped, no object is saved, so none is nuked and nothing becomes garbage. If the directory sits over the line with little garbage in it, compactions free nothing and saves would stay stopped for good. So once two forced requests in a row have freed less than a memtable each (the gap has reached 20 s), every new object refused for `disk=` also nukes the least recently used object (`c_cap_nuke_stuck`), until saves resume. The cache turns over only as fast as new objects come, and their bodies are mostly in the oldest blob files, the ones blob garbage collection reaches. Each time these nukes add up to about a memtable, counted at the average object size, the gap goes back to 5 s, so the next compaction does not wait out the back-off. The last resort is off while the directory cannot be read or the filesystem is short of space, since no compaction could follow, and it ends as soon as saves resume. With `nuke_limit=0` there is no last resort, and saves can stay stopped for good.

With `disk=`, RocksDB keeps four info logs of at most `disk=` ÷ 256 each (between 1M and 64M), and the MANIFEST starts a new file at the same size.

`blob_gc=0` with `disk=` is refused: a blob file is then reclaimed only when every body in it is deleted, which a cache that keeps some objects for a long time may never reach, and the last resort could nuke the whole cache trying.

### Blob garbage collection

A compaction of the body column family moves the live bodies out of the oldest `gc_cutoff=` share of blob files, so those files can be deleted. At RocksDB's default of 0.25, that moves about a fifth of live bytes at every body compaction, so the bytes written per object grow with the size of the cache. With 4.4 KB objects at 1 GB of live data, the process wrote 23.0 KB per object at 0.25, WAL included; at 0.05 it wrote 5.3 KB per object at 1.1 GB and 10.3 KB at 2.3 GB.

Collection stays cheap while the cutoff covers no more blob files than one body compaction adds, which is four memtable flushes. So with `disk=` the default is 4 × `memtable=` over the live target, at most 0.1: 0.0625 at `disk=2G` with a 16M memtable, 0.0139 at `disk=9G`, and about 0.005 at `disk=26G`. The cap of 0.1 applies below about 1.3G, where the formula would give large cutoffs and body compactions to match. Without `disk=` the default stays 0.25. Load tests at `disk=2G` and `disk=9G`, with a hot set read at twice the rate of new objects, kept the directory at 1.1 to 1.5 times live bytes at the default; cutoffs below 0.0139 have not been measured. `g_gc_cutoff` shows the cutoff in use, times 1000.

The cutoff also sets the size of the largest compaction, as a share of live bytes: 0.25 to 0.544 at 0.25, 0.1 to 0.15 at 0.1, 0.02 to 0.075 at 0.05 and 0.017 at 0.02, measured under churn. The reserve grows with the cutoff to match, so a `gc_cutoff=` above the default needs a larger `disk=`; one above about 0.36 is refused with any `disk=`.

### Restart with caps

The loader restores every saved object as a stub. If the database holds more than the caps allow, for example after a cap was lowered, the loader keeps the newest objects by creation and deletes the rest, with one range delete per column family, before it restores anything. It logs how many it dropped, and `c_restore_capped` counts them. LRU order does not survive a restart, so creation order is the best one available. Finding where to cut means reading the meta and fixed records newest first, once, before the usual pass, so with a cap set, startup reads them twice. An orderly stop tells the loader to stop, waits for it to release its ban-list hold, then stops the ban lurker and the remaining Hogan workers. An unvisited record can name a completed ban that retires during that stop, so the next open drops it and refetches from origin. This is a bounded cache-availability loss; it cannot revive an acknowledged invalidation.

The first directory scan runs before any fetch can save, so if the files are still over `disk=`, saving starts stopped and the flush and compaction requests begin. Dropping the oldest objects usually brings the files back under, because their bodies sit in the oldest blob files, which then become garbage whole. If the files stay over while live bytes are within the live target, the garbage is in blob files that also hold live bodies. Hogan then keeps saves stopped and keeps asking for compactions, each of which moves the live bodies out of the oldest `gc_cutoff=` share of blob files, so the space comes back over several requests, backing off as described above while they free little. Meanwhile new objects are not saved, and stay in hogan's RAM within the budget above. Hogan does not nuke objects to bring physical bytes down, apart from the last resort above, and it does not raise the cutoff to collect everything at once, because that compaction would first write up to all the live bytes again, on a disk that is already full.

After `disk=` is lowered across a restart, the filesystem itself needs free room for one body compaction, because a compaction writes its output before it deletes its input. With less, saves stay stopped and hogan asks only for flushes until other files make room or a flush frees enough. Hogan refuses a `disk=` that does not fit in the database's size plus the free space, but other files can still take the space later, and on ext4 the blocks kept for root are not free space to an ordinary user.

## On-disk format

This is format 5. Every saved object has one primary record in each of three column families, all keyed by the object's id as 8 bytes, big-endian. The three are written in one batch when the object is saved and deleted in one batch when it is freed. Records are in host byte order.

| Column family | Record | Size | Written |
|---|---|---|---|
| `meta` | magic `HGM5`, version, `t_origin`, `ttl`, `grace`, `keep`, ban time | 40 B | at the save, again on every TTL or ban change that alters them, and by the loader for each object it attaches to the newest ban |
| `fixed` | magic `HGF5`, version, `oa_present`, digest, body length (OA_LEN), VXID, Vary length, object flags (OA_FLAGS), one byte of Hogan flags (bit 0 means tagged), the length of the headers and ESI data in the body record, then the Vary string and versioned packed tag digests (or explicit untagged record) | 64 B plus Vary and packed tags | once, at the save |
| `body` | magic `HGA5`, version, headers length, ESI data length, gzip bits, last-modified time (56 B), then the stored headers, the ESI data and the body | 56 B plus headers, ESI data and body | once, at the save |

A TTL or ban change rewrites only the 40 B meta record, built from the objcore without touching the object's headers. `meta` and `fixed` keep their records in SST files, and only `body` uses BlobDB, so the Vary string can be read without touching a blob.

The `tag_gen` family stores purge digest generations; floor and sequence records are committed with them. Purges sync their own WAL batch before acknowledgement, independently of ordinary save `sync=`. Hits and deliveries must check `hogan.stale()`; see [disk tags](docs/disk-tags.md).

The default column family holds the bans and `id_mark`, a number above every id ever written. On restart the allocator also advances above the purge high-water mark and floor. IDs are issued from it, so no id that reached disk is issued again, even after the newest objects are deleted, or a database in another format is cleared, and the cache restarts. Each save that reaches the mark moves it 1,048,576 ids ahead in the same batch. At startup the mark is also written if the newest record is above it, which is the case for a database from a build without the mark.

At startup the loader reads `meta` and `fixed` side by side in one pass, and that is all it reads: each live object comes back as a stub. A reload is one Get of the `body` value; a reload of the body alone, for an object whose headers are already in RAM, copies only the body out of it. The loader logs how long it took, in three parts that add up to the total: `hogan: restored N objects (K moved to the newest ban), skipped M, in S s: A s cap scan, B s waiting for the newest ban, C s loading`. The cap scan is the pass over `meta` and `fixed` that `objects=` or `disk=` makes before the loop, with the range delete when it drops objects; without either cap it is next to nothing. The wait is for the newest ban at start to be on disk, since every record the loader queues names it. `g_loaded` is 0 from the moment the store opens and becomes 1 once the loader has ended and `c_restored`, `c_restore_skip` and `c_restore_newest` hold their final values; it also becomes 1 for a store with nothing to restore, where `c_restored` stays 0. It says the loader ended, not that it succeeded. The loader's metadata updates may still be queued then; `g_queue_items` reaching 0 says they are written.

Vinyl adds a ban with no tests at every start, as a placeholder. An object restored at its saved ban would be moved to that placeholder at its first lookup, which takes Vinyl's ban lock, and hogan would rewrite its `meta` record from the hit path. So when every ban newer than an object's saved ban is completed (has no tests left), the loader attaches the object to the newest ban instead, and queues a `meta` record naming it before the object becomes visible. The first lookup then has nothing to test and writes nothing. That costs one `meta` write per restored object at every start, made by the writer while the cache starts serving. The rewrite is needed: once no object points at the old ban, Vinyl retires it and the stop saves the list without it, and the next start would drop every object whose record still named it. An object with a ban that still has tests above its saved one, such as a `req.*` ban, is attached to its saved ban as before, and its first lookup tests it. `c_restore_newest` counts the objects moved.

Hogan reads Vinyl's ban list for this once, in its open call on the CLI thread, before Vinyl reports the placeholder to the stevedores: the newest ban, and the time of the newest ban that is not completed. It changes nothing in Vinyl's bans. Metadata records do not count against `queue=`, so the loader waits while the queue holds more than two batches of metadata updates (see Writes and durability); a write outage at startup therefore holds the restore until writes resume. A clean stop interrupts that wait and waits for the loader to release the list before Vinyl stops the ban lurker. Before queueing anything, the loader waits until the placeholder is on disk: its own key written, or, if that failed, a ban list export written that holds it. During a write outage at startup that wait, too, lasts until writes resume. Only if the export is not even queued (its newest ban unknown, or no memory) does the loader go on without it; kill -9 could then leave records naming a ban that is not on disk, and those objects are dropped at the next start. With two persistent hogan stevedores, the second one's reload could add bans after the first has read the list; hogan does not support that.

Stopping partway through restoration can cause unvisited objects to be dropped on the next start: their metadata can still name an old completed ban, which shutdown retires because no restored object holds it. The next loader rejects that missing ban and refetches from origin. A clean interrupted restore therefore preserves the tag-purge freshness contract but does not promise retention of every cached object. Include that cold-refill load in deployment planning.

A database written in another format is cleared at the first start: the first record whose magic or version does not match triggers one range delete of every object record, and the bans are kept. `c_restore_skip` counts the records dropped. Hogan keeps no other compatibility with earlier formats.

The column families are `default`, `meta`, `fixed`, `body` and `tag_gen`. RocksDB refuses to open a database that holds any other column family, such as the `tag_objects` and `object_tags` families in format-5 stores written by builds that kept a tag index. Hogan then logs the RocksDB error, which names those families, and the child panics with "hogan: cannot open RocksDB", so vinyld does not start. Remove the database directory to start with an empty cache.

## Building and testing

Everything is built and tested inside Docker:

- `scripts/docker-test.sh` builds RocksDB, Vinyl and hogan and runs the VTCs in `tests/`. With `HOGAN_DEBUG=0` the VTCs that use a `test_*` option are skipped, and the script says so.
- `scripts/docker-mixed-load.sh` runs a mixed read, insert and purge load outside vtest and prints counters every second.
- `scripts/docker-test-cleanup-verifier.sh` checks the independent audit against exact ID/version/tag/history fixtures, including deliberate corruption and stores left by the walker. The main VTC suite also audits real Hogan stores against HTTP witnesses, telling the audit the suite's `walk=` setting.

The scripts run in an image built from `docker/build.Dockerfile` and tagged `hogan-build:` followed by the first 12 digits of that file's SHA-256, so a change to the Dockerfile gives a new image. `HOGAN_IMAGE` names another image to use instead.

### The bundled RocksDB

Hogan does not use the system's RocksDB. `libhogan.so` has its own copy linked in statically and exports none of its symbols; the only dynamic symbols it defines are the `hogan_tag_*` functions that `libvmod_hogan.so` calls. There are three reasons:

- vinyld loads extensions with `RTLD_GLOBAL`. An exported RocksDB symbol could then be bound by another library in the process, or be replaced by that library's own definition.
- vinyld may load a copy of the extension from its working directory, where a shared RocksDB installed next to the original would not be found.
- A distribution's RocksDB may be built for debugging. Ubuntu's `librocksdb` 9.11.2-1 is compiled with assertions and SyncPoint hooks.

RocksDB's source is not in this repository. `rocksdb.pin` names the release: the version, the upstream commit the release tag points to, the URL of the release tarball and the tarball's SHA-256. `scripts/build-rocksdb.sh` runs inside the build container, and the test scripts call it before `make`. It does this:

1. It looks for `rocksdb-<version>.tar.gz` in `.work/distfiles/` and downloads it from the pinned URL only if the file is not there.
2. It stops unless the file's SHA-256 is the pinned one.
3. It builds `librocksdb.a` with RocksDB's own Makefile: static, position-independent, without assertions or SyncPoint, with the processor's CRC32C instructions (SSE4.2 and PCLMUL on x86-64, the CRC and PMULL extensions on aarch64), and with Snappy as the only compression library. The comments in the script give the reason for each setting.
4. It prints the directory that holds the result, which `make` takes as `ROCKSDB=`.

Built copies are kept under `.work/rocksdb/`, in one directory for each tarball checksum, architecture and set of build settings, so RocksDB is compiled once and not for every test run. A first build takes four to five minutes on eight to ten cores.

Snappy is there because hogan leaves SST compression at RocksDB's default, which is LZ4 when RocksDB is built with it, then Snappy, then no compression; this build has Snappy and not LZ4. Blob files, which hold the bodies, are not compressed. `libhogan.so` links Snappy and the C++ runtime dynamically, so at run time it needs `libsnappy.so.1`, `libstdc++.so.6`, `libgcc_s.so.1`, `libm.so.6` and `libc.so.6`. On Debian and Ubuntu the first two come from the packages `libsnappy1v5` and `libstdc++6`.

`make` runs `scripts/check-build.sh` after it links, and the build fails if any of these does not hold:

- `libhogan.so` defines no dynamic symbol other than the ones listed in `src/libhogan.map`, all of them named `hogan_*`, and none with unique binding.
- `libhogan.so` does not need a shared RocksDB and imports no RocksDB symbol. Weak references are allowed: RocksDB has two functions an application may define for it to call (`RocksDbThreadYieldAndCheckAbort` and `rocksdb_write_prepared_TEST_ShouldClearCommitCache`), and the compiler leaves a weak reference to the initialiser of a thread-local variable. These stay unbound unless something else in the process defines those names; Ubuntu's `librocksdb` does not.
- `libhogan.so` exports every `hogan_*` function that `libvmod_hogan.so` imports.
- The RocksDB archive refers to no assertion handler and has no `rocksdb::SyncPoint` member, and its CRC32C code contains the processor's CRC and carry-less multiply instructions.

**Building without network access.** Put the tarball in `.work/distfiles/` beforehand. A build that calls `scripts/build-rocksdb.sh` itself, such as a package build, can instead set `HOGAN_DISTFILES` to the directory that holds the tarball, and `HOGAN_ROCKSDB_CACHE` to where built copies are kept. The Docker test scripts do not pass these two variables into the container.

**Upgrading RocksDB.** Change `ROCKSDB_VERSION`, `ROCKSDB_COMMIT`, `ROCKSDB_URL` and `ROCKSDB_SHA256` in `rocksdb.pin`, then run every test script. The first of them builds the new release into a new directory under `.work/rocksdb/`; the old directory can be removed.

**Tools that open a store themselves.** `tools/hogan_cleanup_verify.py` and some test helpers use RocksDB's C API directly, and `libhogan.so` gives them none of it. `scripts/build-rocksdb.sh` therefore also links the same objects into `tools/librocksdb.so` in the directory it prints, and writes that directory's name to `.work/rocksdb/current`. The verifier loads only the library named in `HOGAN_ROCKSDB_LIB` and stops if the variable is unset or names no file; it never uses a system RocksDB. The test scripts set the variable from the build, and the qualification launch scripts set it from `current` in the tree they mount. vinyld is never given this library.

**Licence.** A `libhogan.so` built this way contains RocksDB, so RocksDB's licence applies to every binary distribution of it: Apache 2.0 or GPLv2, at the recipient's choice. The build copies RocksDB's licence files to `licenses/` in the directory it prints, so that a package can ship them.

## Writes and durability

Saves, metadata updates and deletes go into one in-process queue. A single writer thread takes up to 256 records at a time, in queue order, and writes them with one `rocksdb_write()`. A run of nothing but metadata updates, such as the update the loader queues for each object it attaches to the newest ban, is taken up to 2,048 at a time; the batch stops in front of the first record of any other kind once it holds 256, so a batch with a save or a delete in it never holds more than 256 records. While it restores, the loader waits once the queue holds more than two such batches, 4,096 records. Request threads and the expiry thread never wait for a RocksDB write, except that a finished fetch waits when the queue already holds more body bytes than `queue=` allows. Saves are never dropped for lack of room in the queue.

With `linger=<µs>` (default 1000), the writer lets a batch with fewer than 256 records fill for up to that long after its first record arrived. A save waiting for room, or stopping, ends the wait at once.

An object freed while its save is still queued is taken out of the queue and nothing is written for it (`c_cancel`). With `tags=`, an object expired or killed while the writer is copying it, which a hit check that finds it purged or a walker kill can do, is not written either, and counts in `c_cancel` too, not in `c_persist_fail`.

What survives a crash:

- **Clean stop:** the writer drains the queue before the child exits, so everything saved before the stop is on disk.
- **kill -9 or a crash of the cache process:** only batches the writer has finished survive. Saves, metadata updates and deletes still in the queue are lost. With the default `linger=1000`, a record can wait up to about 1 ms longer before its batch is written, so that much more can be lost. `g_queue_items` counts records from when they are queued until their batch has been written. When it reads 0, nothing is pending. A lost delete means a purged object can come back after the restart; a lost metadata update means the object comes back with its previous TTL or ban time.
- **Power loss:** with the default `sync=0`, the WAL is handed to the kernel on every batch but not fsynced, so recently written batches can also be lost. `sync=1` fsyncs on every batch.

A new ban is written to RocksDB at once, under its own key, and is not part of this window. The whole ban list, which Vinyl exports at every start and stop and after a new ban's key could not be written, goes through the queue like a delete. It is written after the deletes and metadata updates queued before it, and it is not written at all if an earlier batch was given up at stop, so a delete that was queued before the export and then lost never leaves the record of a banned object with a shortened list. A delete not yet queued when Vinyl exports, such as one for an object still waiting in the expiry thread's inbox at a stop, is not covered. If a new ban's key could not be written, that ban reaches disk only with the export that follows, so until then kill -9 loses it. While batch writes fail, every new ban's key fails too and Vinyl exports after each one; only one export waits in the queue, the one whose snapshot has the newest ban (of two with the same newest ban, the later to arrive). An export replaces only the keys of bans added up to the newest ban in Vinyl's snapshot: a ban added while the export waits keeps its key. Hogan finds that ban among the last 1024 reported by their time, which Vinyl does not keep unique; if the time is shared, or a ban at least as late has dropped out of those 1024, the export is not written and the list on disk stays.

### When a batch write fails

The writer writes the same batch again, with a pause that doubles from 1 ms to a second, until RocksDB takes it, and only then takes the next batch. Its objects stay in RAM meanwhile, because their only copy is there, and so does every save queued behind it. Objects saved in earlier batches are still dropped as usual. `stderr` gets one line when a batch fails and one when it is written. A save that finds the queue full while writes fail is not made, rather than holding its fetch for the whole outage (`c_persist_fail`); the object stays in RAM unsaved, within the keep budget, as described under "Objects hogan does not save". Deletes and metadata updates keep queuing behind the failed batch, with no limit: 120 bytes for each delete or metadata update, before the allocator's own overhead.

RocksDB latches some errors: after a failed WAL creation, for one, every write returns the same error until the database is reopened. Hogan does not reopen it while running, so such an outage lasts until the child restarts. At stop the writer gives each batch one more try, then gives it up, and logs how many records were lost. Saves acknowledged before the outage are on disk and come back after the restart; deletes queued during it do not reach disk, so objects purged or nuked during the outage come back too.

A failed flush or compaction can latch writes the same way, with no write of hogan's own failing first: a compaction that finds a damaged file, or a flush that cannot create its output file. `c_rocksdb_bg_errors` counts these failed jobs, from RocksDB's `rocksdb.background-errors` property, read about once a second. Each time it rises, hogan logs one line, to the child's stderr (which the manager passes to syslog) and as an `Error` record with no VXID in the VSL:

```
hogan: RocksDB background flushes or compactions failed: 1 since start, 1 new; writes may be refused until the child restarts; RocksDB's LOG in /var/lib/hogan has the error
```

The figure only goes up, and it goes back to 0 only when the child restarts and the database is reopened. A rise does not by itself mean writes are refused: after some errors RocksDB goes on taking writes and runs the job again, and every failed try counts. Whether writes are refused shows in `c_write_fail` and `g_write_failing` once saves come in, and RocksDB's `LOG` in the database directory names the error. A batch write that fails in the writer is not counted, even when RocksDB latches its error, as with a failed WAL write: that shows in `c_write_fail`.

An outage is not a working RAM-only mode. New objects stay in RAM for `shortlived` seconds only while the finished objects not saved stay within the keep budget, an eighth of the RAM size; the rest expire when their fetch ends. The failing batch and the saves queued behind it stay until they are written. If those fill RAM, Vinyl's LRU nukes the oldest objects, which are stubs and free nothing (`c_stub_slim`). Before objects not saved had their TTL cut, one outage in a test with 4M of RAM nuked every stub and left 127 objects of 3,081, and some misses got a 503.

### Open files

Without a bound RocksDB keeps every table and blob file it has opened open, and BlobDB writes one blob file per memtable flush, so a cache keeps about its body bytes divided by `memtable=` of them: 801 blob files and 256 SSTs at 3M objects and 128m. When the process runs out of descriptors, the next file RocksDB opens fails, and if that is a new WAL, RocksDB takes no more writes (above).

At startup hogan raises the soft open file limit to the hard one and sets RocksDB's `max_open_files` to half of it, less 64 for the files RocksDB keeps open outside its table cache (WAL, MANIFEST, LOG, files being flushed or compacted). Open blob files count against the same bound. The other half is left for Vinyl's sockets. Past the bound, RocksDB closes the least recently used files and reopens them when it reads them again. `stderr` gets one line with the limit, the bound and the table and blob files present, and a warning if the limit cannot be raised, if it leaves RocksDB fewer than 1024 files, or if there are already more files than the bound.

## Counters

The `HOGAN.<name>.*` counters are described in `src/VSC_hogan.vsc`. The write-behind ones are `g_queue_items`, `g_queue_bytes`, `c_queue_wait` (saves that waited for room), `c_cancel`, `c_copy_wait` (frees that waited while the writer copied the body), `c_batch`, and for linger `c_batch_full`, `c_linger_timeout` and `c_linger_cut`, which say how each lingering batch ended. `c_overcommit` counts reloads that went over the RAM size, and `g_overcommit_bytes` is how far over it RAM is now. `c_persist_fail` counts saves, metadata updates and deletes that were never written: saves whose record could not be allocated or that found the queue full while writes failed, saves the writer could not copy, and batches given up at stop. Saves not made because their object went first are cancels, not failures. `c_write_fail` counts failed batch writes, every try; `c_write_recover` counts batches written after failing; `g_write_failing` is 1 while the writer is trying a failed batch again. `c_ban_fail` counts new bans whose key could not be written, `c_ban_export` the ban lists written and `c_ban_export_skip` those not written.

`c_fail` counts every allocation hogan refused. Two counters split it by cause: `c_fail_tries` when the eviction passes together freed less than the allocation needed and the retries ran out, and `c_fail_nofree` when the eviction passes freed nothing. A pass looks at 64 objects and moves those it cannot drop, because they are in use or not yet on disk, to the back of the list; an allocation makes up to 16 passes that free nothing, 1,024 objects, before it gives up. Objects in use gather at the front: a conditional fetch holds the stale object whose headers it read back until the origin answers. What is left of `c_fail` is malloc failures.

A fetch whose own evictions freed at least its size takes that room even if other allocations used it first, going over the RAM size by up to its own size (`c_fetch_over`). Without that, at a small RAM size, where every fetch has to evict, concurrent fetches take each other's room until one runs out of retries, and Vinyl then nukes a whole object that only needed to leave RAM. Later allocations drop the overshoot again.

Five gauges show what RocksDB is doing in the background: `g_rocksdb_compactions` and `g_rocksdb_flushes` (jobs running), `g_rocksdb_pending_bytes` (RocksDB's estimate of the bytes compaction still has to rewrite, summed over the column families), and `g_rocksdb_write_delayed` and `g_rocksdb_write_stopped` (1 while RocksDB slows writes down or takes none). A thread of their own reads them from RocksDB's properties about once a second, so request threads never wait for them, and a job shorter than a second may not show; RocksDB's `LOG` has the exact times of every flush and compaction. The same thread reads `c_rocksdb_bg_errors`, the flushes and compactions that failed (see "When a batch write fails").

`c_persist_bytes`, `c_reload_bytes` and `g_queue_bytes` count body bytes only, without the attribute block in front of the body.

`g_stub` is the number of stubs, objects with nothing in RAM but the stub (they are also in `g_ondisk`). `c_attr_evict` counts objects dropped whole and `c_attr_reload` objects read back from a stub; `c_attr_reload_body` is the part of those that read the body in the same Get, and they are in `c_reload` as well. `c_reclaim` counts the times the writer thread dropped objects to bring RAM back within the RAM size. `c_stub_slim` counts slims of objects that were already stubs. `c_placeholder` counts objects turned into placeholders after a failed read; they are in `c_reload_fail` too. `c_body_read_fail` counts objects killed because their headers were in RAM and their body could not be read back; they are in `c_reload_fail` too. `c_overcommit` counts every reload, of attributes or body, that went over the RAM size.

The caps' counters are described under "Caps" above: `g_objects`, `g_live_bytes`, `c_cap_nuke_objects`, `c_cap_nuke_disk`, `c_cap_nuke_stuck`, `c_cap_over`, `g_cap_over_objects`, `g_cap_over_bytes` and `g_nuked_pending`; with `disk=`, `g_disk_bytes`, `g_disk_reserve`, `c_disk_full`, `c_late_disk_full`, `c_too_big`, `c_late_too_big`, `c_disk_compact` and `c_disk_compact_stopped`; for objects not saved, `g_unsaved_bytes`, `g_unsaved_fetch_bytes`, `g_unsaved_peak`, `c_unsaved_kept`, `c_unsaved_expired`, `c_unsaved_resumed`, `c_unsaved_transient`, `c_unsaved_dropped`, `c_unsaved_fail`, `c_unsaved_at_end` and `c_unsaved_recut`, under "Objects hogan does not save"; and `g_gc_cutoff` and `c_restore_capped`. `g_objects` and `g_live_bytes` are kept with the caps off too.
