# hogan

Hogan is a Vinyl stevedore that serves objects from RAM and saves every finished object to RocksDB, with bodies in a BlobDB column family. When RAM is full, idle saved objects are dropped whole, body, headers and ESI data, and only a 48 B stub stays next to Vinyl's objcore; they are read back from RocksDB when they are next needed. Objects and bans come back after a restart.

It is built as a Vinyl extension (`-E libhogan.so`) and is used with:

```
vinyld -E /path/to/libhogan.so -s hogan=hogan,/var/lib/hogan,2G[,key=value...]
```

## Options

| Option | Default | Meaning |
|---|---|---|
| `memtable=<bytes>` | RAM/8, at least 16M and at most 256M | Body write buffer, up to three of them. The meta and fixed column families get an eighth of it each, up to two. |
| `blockcache=<bytes>` | 16M | RocksDB block cache, one LRU shared by every column family. It holds data blocks of the `meta`, `fixed` and `body` SST files, and their index and filter blocks too. Hogan sets no blob cache, so blob reads do not go through it. |
| `min_blob=<bytes>` | 0 | Smallest body column family value stored as a blob. The value is the attribute block (56 bytes, plus the headers and any ESI data) followed by the body. |
| `sync=0\|1` | 0 | fsync the WAL on every batch. |
| `direct_reads=0\|1` | 1 | Open SST and blob files for reading with O_DIRECT. It is on by default because buffered reads make the page cache a second cache outside the RAM size, so the RAM size no longer describes the memory hogan uses. Fellow reads with direct I/O too, and every 3M-object benchmark ran with direct reads. The cost: when the whole data set fits in the page cache, buffered reads are faster. At 100k objects and a 256M RAM size, buffered reads gave 117,214 warm-hit RPS against 111,662, and 21,963 mixed-read RPS against 20,459. |
| `direct_writes=0\|1` | 1 | Write the SST and blob files of flushes and compactions with O_DIRECT, bypassing the page cache. The WAL stays buffered. It is on by default because buffered writes filled about 12 GiB of page cache after a fill of 3M objects, and direct writes cost nothing measurable in throughput, CPU or latency. |
| `blob_gc=0\|1` | 1 | Blob garbage collection. With 0, the bodies of deleted and replaced objects are never reclaimed and the database only grows, so it is for diagnosis, not for production. |
| `queue=<bytes>` | min(64M, RAM/8) | Most body bytes waiting for the writer. A finished fetch waits for room beyond it. |
| `linger=<µs>` | 1000 | How long the writer lets a short batch fill, from the arrival of its first record. 0 turns it off. |
| `test_read_fail=<n>` | off | Test builds (`HOGAN_DEBUG=1`) only: the *n*th RocksDB read of a reload, counted from 1, fails as if RocksDB had returned an error. |
| `test_write_fail=<path>` | off | Test builds only: while the file exists, every batch write fails as if RocksDB had returned an error. |
| `test_nofile=<n>` | off | Test builds only: set the open file limit to *n* (at least 64) instead of raising it. |

A filesystem without O_DIRECT, such as ramfs, or tmpfs on older kernels, needs `direct_reads=0,direct_writes=0`. With either of them on, RocksDB refuses to open the database and vinyld does not start; the error names the options that are on.

The memtable default scales with the RAM size: 2G gets 256M, 256M gets 32M, and anything up to 128M gets 16M. An explicit `memtable=` wins.

### Memory outside the RAM size

The RAM size covers bodies and object headers only. RocksDB's write buffers and block cache come on top, up to:

```
3 × memtable + 2 × memtable/8 + 2 × memtable/8 + blockcache = 3.5 × memtable + blockcache
```

At the defaults that is 912M at 2G, 128M at 256M and 72M at 128M or less. The batch the writer is building (up to the queue size in body copies) and Vinyl's own memory come on top of that. The write buffers hold recently saved bodies, which is why the memtable default scales with the RAM size: a fixed 256M next to a 256M budget would serve much of the traffic meant to come from disk out of the memtable.

### Per-object memory

Sizes are jemalloc chunks:

| What | Per object | When | Counted in the RAM size |
|---|---|---|---|
| Object headers (`struct object`, 128 B, plus the stored headers) | about 304 B charged, a 320 B chunk, with typical headers | while the object is in RAM | yes |
| `struct hogan_st` (72 B), one per allocation | 80 B chunk | one for the headers and one per body chunk, while they are in RAM | no |
| `struct hogan_obj` (48 B, plus the Vary string) | 48 B chunk; 80 B with a typical `Vary: Accept-Encoding` | always | no |
| `struct hogan_res` (48 B) | 48 B chunk | while the object is in RAM | no |
| Save record (`struct hogan_rec`, 64 B) | 64 B chunk | while the save is queued | no |
| Vinyl core: objcore (168 B), objhead (112 B) and the rest | about 408 B | always | no |

### Eviction

Eviction drops the whole object: the body, `struct object` with its headers, and the ESI data. What stays is the objcore and `struct hogan_obj` (the stub, 48 B plus the Vary string). The design estimates such an object at 488 B: 48 B of stub, 408 B of Vinyl and about 32 B that could not be attributed, or 520 B with a typical Vary. None of it is charged to the RAM size, so the RAM size only has to hold the objects in use, and a small one such as 128m should be able to serve millions of objects. That is an estimate; it has not been measured on a full-size cache. The loader restores every object as a stub too, so a small RAM size survives a restart with millions of objects.

The stub answers everything Vinyl asks without a request: the VXID, Vary, body length and object flags (see below). Lookups match Vary against it, and the expiry thread, purges and frees never read the disk. Anything else reads the object back from RocksDB in one Get:

- A delivery (a hit, or a stale object whose body is copied after a backend 304) reads the headers, ESI data and body together, and may drop other objects to make room.
- A read of a header without the body, such as `obj.http` in `vcl_hit`, an `obj.http` or `obj.status` ban checked by the lurker or at lookup, or the headers of a stale object for a conditional fetch, reads the headers and ESI data only. These reads may hold the objhead lock, and Vinyl's callers cannot handle a failure, so they never drop anything and never fail for lack of room. They go over the RAM size instead (`c_overcommit`, `g_overcommit_bytes`), and the object goes to the front of the eviction list. The writer thread then drops objects until RAM is back within the RAM size (`c_reclaim`), so the RAM size is a soft limit while bans are being checked. An object read back this way keeps its headers in RAM; a later delivery reads only its body.

An `obj.http` ban therefore makes the lurker read every evicted object once, and a ban the lurker cannot evaluate (one using `req.*`) makes each lookup read the matching object's headers under the objhead lock, which blocks other lookups of the same URL for one disk read.

If a read fails, hogan cannot leave the object a stub, because Vinyl has no failure path for attribute reads. It turns the object into a placeholder instead: a 503 with no headers and a length of 0, which it expires at once (`c_placeholder`). The request whose read failed, if it was a hit, gets a 503 with `Content-Length: 0`, never another object's headers or body, and the next request is a miss.

At startup the loader brings every saved object back as a stub, from its `meta` and `fixed` records alone, with no read of the `body` column family. Nothing is charged to the RAM size, so restart time follows the number of objects, not the volume of bodies. The first delivery or attribute read reads the object back as above. A `body` record that cannot be read is found then, and the object becomes a placeholder, rather than being dropped at startup.

### Attributes kept in the stub

`struct hogan_obj` also keeps copies of four attributes: VXID, Vary, the body length and the object flags. Vinyl reads these without asking for the body, and the expiry thread reads the VXID with no lock at all, so hogan serves them from its own copy rather than from the headers. Private and hit-for-miss objects get no `struct hogan_obj`, are never saved, and are served entirely by Vinyl's simple storage methods. The same happens to an object whose Vary string is longer than 65535 bytes or whose `struct hogan_obj` cannot be allocated.

### Body reloads over the RAM size

An object read back from disk for a delivery is allocated even when dropping other objects cannot make room for it, because Vinyl has already sent the response headers and a failure would truncate the response. That happens when every object in RAM is still waiting to be saved or being delivered, or when other allocations keep taking the room that was freed. Such a reload goes over the RAM size by its size and counts in `c_overcommit`. `g_overcommit_bytes` shows how far RAM is currently over the RAM size. While it is above 0, every allocation drops enough objects to cover the overshoot as well as itself, and frees reduce it too. The overshoot is about the objects being delivered at the time. Ordinary fetch allocations still fail when RAM is full, and Vinyl then LRU-nukes objects.

Attribute reads without the body always go over the RAM size, and the writer thread wins the overshoot back as described above, also when no fetch follows.

## On-disk format

This is format 2. Every object has one record in each of three column families, all keyed by the object's id as 8 bytes, big-endian. The three are written in one batch when the object is saved and deleted in one batch when it is freed. Records are in host byte order.

| Column family | Record | Size | Written |
|---|---|---|---|
| `meta` | magic `HGM2`, version, `t_origin`, `ttl`, `grace`, `keep`, ban time | 40 B | at the save, and again on every TTL or ban change that alters them |
| `fixed` | magic `HGF2`, version, `oa_present`, digest, body length (OA_LEN), VXID, Vary length, object flags (OA_FLAGS), one byte reserved for hogan's own flags (0), then the Vary string | 60 B plus Vary | once, at the save |
| `body` | magic `HGA2`, version, headers length, ESI data length, gzip bits, last-modified time (56 B), then the stored headers, the ESI data and the body | 56 B plus headers, ESI data and body | once, at the save |

A TTL or ban change rewrites only the 40 B meta record, built from the objcore without touching the object's headers. `meta` and `fixed` keep their records in SST files, and only `body` uses BlobDB, so the Vary string can be read without touching a blob.

The default column family holds the bans and `id_mark`, a number above every id ever written. Ids are issued from it, so no id that reached disk is issued again, even after the newest objects are deleted, or a database in another format is cleared, and the cache restarts. Each save that reaches the mark moves it 1,048,576 ids ahead in the same batch. At startup the mark is also written if the newest record is above it, which is the case for a database from a build without the mark.

At startup the loader reads `meta` and `fixed` side by side in one pass, and that is all it reads: each live object comes back as a stub. A reload is one Get of the `body` value; a reload of the body alone, for an object whose headers are already in RAM, copies only the body out of it. The loader logs how long it took: `hogan: restored N objects, skipped M, in S s`.

A database written in another format is cleared at the first start: the first record whose magic or version does not match triggers one range delete of every object record, and the bans are kept. `c_restore_skip` counts the records dropped. Hogan keeps no other compatibility with earlier formats.

## Building and testing

Everything is built and tested inside Docker:

- `scripts/docker-test.sh` builds Vinyl and hogan and runs the VTCs in `tests/`. With `HOGAN_DEBUG=0` the VTCs that use a `test_*` option are skipped, and the script says so.
- `scripts/docker-mixed-load.sh` runs a mixed read, insert and purge load outside vtest and prints counters every second.

## Writes and durability

Saves, metadata updates and deletes go into one in-process queue. A single writer thread takes up to 256 records at a time and writes them with one `rocksdb_write()`. Request threads and the expiry thread never wait for a RocksDB write, except that a finished fetch waits when the queue already holds more body bytes than `queue=` allows. Saves are never dropped for lack of room in the queue.

With `linger=<µs>` (default 1000), the writer lets a batch with fewer than 256 records fill for up to that long after its first record arrived. A save waiting for room, or stopping, ends the wait at once.

An object freed while its save is still queued is taken out of the queue and nothing is written for it (`c_cancel`).

What survives a crash:

- **Clean stop:** the writer drains the queue before the child exits, so everything saved before the stop is on disk.
- **kill -9 or a crash of the cache process:** only batches the writer has finished survive. Saves, metadata updates and deletes still in the queue are lost. With the default `linger=1000`, a record can wait up to about 1 ms longer before its batch is written, so that much more can be lost. `g_queue_items` counts records from when they are queued until their batch has been written. When it reads 0, nothing is pending. A lost delete means a purged object can come back after the restart; a lost metadata update means the object comes back with its previous TTL or ban time.
- **Power loss:** with the default `sync=0`, the WAL is handed to the kernel on every batch but not fsynced, so recently written batches can also be lost. `sync=1` fsyncs on every batch.

Bans are written to RocksDB at once and are not part of this window.

### When a batch write fails

The writer writes the same batch again, with a pause that doubles from 1 ms to a second, until RocksDB takes it, and only then takes the next batch. Its objects stay in RAM meanwhile, because their only copy is there, and so does every save queued behind it. Objects saved in earlier batches are still dropped as usual. `stderr` gets one line when a batch fails and one when it is written. A save that finds the queue full while writes fail is not made, rather than holding its fetch for the whole outage; the object stays in RAM unsaved until Vinyl's LRU nukes it (`c_persist_fail`). Deletes and metadata updates keep queuing behind the failed batch, with no limit: 64 bytes per delete, and about 100 per metadata update.

RocksDB latches some errors: after a failed WAL creation, for one, every write returns the same error until the database is reopened. Hogan does not reopen it while running, so such an outage lasts until the child restarts. At stop the writer gives each batch one more try, then gives it up, and logs how many records were lost. Saves acknowledged before the outage are on disk and come back after the restart; deletes queued during it do not reach disk, so objects purged or nuked during the outage come back too.

An outage is not a working RAM-only mode. New objects stay in RAM, which fills, and Vinyl's LRU then nukes the oldest objects, which are stubs and free nothing (`c_stub_slim`). In a test with 4M of RAM, one outage nuked every stub and left 127 objects of 3,081, and some misses got a 503.

### Open files

Without a bound RocksDB keeps every table and blob file it has opened open, and BlobDB writes one blob file per memtable flush, so a cache keeps about its body bytes divided by `memtable=` of them: 801 blob files and 256 SSTs at 3M objects and 128m. When the process runs out of descriptors, the next file RocksDB opens fails, and if that is a new WAL, RocksDB takes no more writes (above).

At startup hogan raises the soft open file limit to the hard one and sets RocksDB's `max_open_files` to half of it, less 64 for the files RocksDB keeps open outside its table cache (WAL, MANIFEST, LOG, files being flushed or compacted). Open blob files count against the same bound. The other half is left for Vinyl's sockets. Past the bound, RocksDB closes the least recently used files and reopens them when it reads them again. `stderr` gets one line with the limit, the bound and the table and blob files present, and a warning if the limit cannot be raised, if it leaves RocksDB fewer than 1024 files, or if there are already more files than the bound.

## Counters

The `HOGAN.<name>.*` counters are described in `src/VSC_hogan.vsc`. The write-behind ones are `g_queue_items`, `g_queue_bytes`, `c_queue_wait` (saves that waited for room), `c_cancel`, `c_copy_wait` (frees that waited while the writer copied the body), `c_batch`, and for linger `c_batch_full`, `c_linger_timeout` and `c_linger_cut`, which say how each lingering batch ended. `c_overcommit` counts reloads that went over the RAM size, and `g_overcommit_bytes` is how far over it RAM is now. `c_persist_fail` counts saves, metadata updates and deletes that were never written: saves whose record could not be allocated or that found the queue full while writes failed, and batches given up at stop. `c_write_fail` counts failed batch writes, every try; `c_write_recover` counts batches written after failing; `g_write_failing` is 1 while the writer is trying a failed batch again.

`c_fail` counts every allocation hogan refused. Two counters split it by cause: `c_fail_tries` when the eviction passes together freed less than the allocation needed and the retries ran out, and `c_fail_nofree` when the eviction passes freed nothing. A pass looks at 64 objects and moves those it cannot drop, because they are in use or not yet on disk, to the back of the list; an allocation makes up to 16 passes that free nothing, 1,024 objects, before it gives up. Objects in use gather at the front: a conditional fetch holds the stale object whose headers it read back until the origin answers. What is left of `c_fail` is malloc failures.

A fetch whose own evictions freed at least its size takes that room even if other allocations used it first, going over the RAM size by up to its own size (`c_fetch_over`). Without that, at a small RAM size, where every fetch has to evict, concurrent fetches take each other's room until one runs out of retries, and Vinyl then nukes a whole object that only needed to leave RAM. Later allocations drop the overshoot again.

Five gauges show what RocksDB is doing in the background: `g_rocksdb_compactions` and `g_rocksdb_flushes` (jobs running), `g_rocksdb_pending_bytes` (RocksDB's estimate of the bytes compaction still has to rewrite, summed over the column families), and `g_rocksdb_write_delayed` and `g_rocksdb_write_stopped` (1 while RocksDB slows writes down or takes none). A thread of their own reads them from RocksDB's properties about once a second, so request threads never wait for them, and a job shorter than a second may not show; RocksDB's `LOG` has the exact times of every flush and compaction.

`c_persist_bytes`, `c_reload_bytes` and `g_queue_bytes` count body bytes only, without the attribute block in front of the body.

`g_stub` is the number of stubs, objects with nothing in RAM but the stub (they are also in `g_ondisk`). `c_attr_evict` counts objects dropped whole and `c_attr_reload` objects read back from a stub; `c_attr_reload_body` is the part of those that read the body in the same Get, and they are in `c_reload` as well. `c_reclaim` counts the times the writer thread dropped objects to bring RAM back within the RAM size. `c_stub_slim` counts slims of objects that were already stubs. `c_placeholder` counts objects turned into placeholders after a failed read; they are in `c_reload_fail` too. `c_overcommit` counts every reload, of attributes or body, that went over the RAM size.
