# hogan

Hogan is a Vinyl stevedore that serves objects from RAM and saves every finished object to RocksDB, with bodies in a BlobDB column family. When RAM is full, the bodies of idle saved objects are dropped and read back from RocksDB on their next delivery. Objects and bans come back after a restart.

It is built as a Vinyl extension (`-E libhogan.so`) and is used with:

```
vinyld -E /path/to/libhogan.so -s hogan=hogan,/var/lib/hogan,2G[,key=value...]
```

## Options

| Option | Default | Meaning |
|---|---|---|
| `memtable=<bytes>` | RAM/8, at least 16M and at most 256M | Body write buffer, up to three of them. The meta column family gets a quarter of it, up to two. |
| `blockcache=<bytes>` | 16M | RocksDB block cache for metadata. |
| `min_blob=<bytes>` | 0 | Smallest body stored as a blob. |
| `sync=0\|1` | 0 | fsync the WAL on every batch. |
| `direct_reads=0\|1` | 0 | Open SST and blob files for reading with O_DIRECT. Flush and compaction writes stay buffered. |
| `queue=<bytes>` | min(64M, RAM/8) | Most body bytes waiting for the writer. A finished fetch waits for room beyond it. |
| `linger=<µs>` | 1000 | How long the writer lets a short batch fill, from the arrival of its first record. 0 turns it off. |

The memtable default scales with the RAM size: 2G gets 256M, 256M gets 32M, and anything up to 128M gets 16M. An explicit `memtable=` wins.

### Memory outside the RAM size

The RAM size covers bodies and object headers only. RocksDB's write buffers and block cache come on top, up to:

```
3 × memtable + 2 × memtable/4 + blockcache = 3.5 × memtable + blockcache
```

At the defaults that is 912M at 2G, 128M at 256M and 72M at 128M or less. The batch the writer is building (up to the queue size in body copies) and Vinyl's own memory come on top of that. The write buffers hold recently saved bodies, which is why the memtable default scales with the RAM size: a fixed 256M next to a 256M budget would serve much of the traffic meant to come from disk out of the memtable.

### Per-object memory

Eviction drops bodies only, so every object keeps its headers in RAM for as long as it is cached. Sizes are jemalloc chunks:

| What | Per object | When | Counted in the RAM size |
|---|---|---|---|
| Object headers (`struct object`, 128 B, plus the stored headers) | about 304 B charged, a 320 B chunk, with typical headers | always | yes |
| `struct hogan_st` (72 B), one per allocation | 80 B chunk | always one for the headers; one more per body chunk while the body is in RAM | no |
| `struct hogan_obj` (48 B, plus the Vary string) | 48 B chunk; 80 B with a typical `Vary: Accept-Encoding` | always | no |
| `struct hogan_res` (48 B) | 48 B chunk | while the body is in RAM | no |
| Save record (`struct hogan_rec`, 64 B) | 64 B chunk | while the save is queued | no |
| Vinyl core: objcore (168 B), objhead (112 B) and the rest | about 408 B | always | no |

An object whose body is on disk therefore takes about 320 + 80 + 48 + 408 = 856 B, or 888 B with a typical Vary. While its body is in RAM it also has a `hogan_res` and one `hogan_st` per body chunk, 128 B more for a body in one chunk. In v1.1 every object had a 192 B `struct hogan_obj`, 144 B more than now. At 3M objects and 1g, worker PSS measured 3.31 GB with volatile tags and 3.06 GB without, 0.43 GB less than v1.1.

Size the RAM so the headers fit with room for bodies: about 304 B × objects is charged against it (about 0.91 GB at 3M objects), and the chunks take about 320 B × objects (0.96 GB). `128m` cannot hold 3M objects; Vinyl LRU-nukes whole objects instead. Hogan's own bookkeeping adds about 128 B per object outside the RAM size, plus the Vary string, and Vinyl's about 408 B.

`struct hogan_obj` also keeps copies of four attributes: VXID, Vary, the body length and the object flags. Vinyl reads these without asking for the body, and the expiry thread reads the VXID with no lock at all, so hogan serves them from its own copy rather than from the headers. Private and hit-for-miss objects get no `struct hogan_obj`, are never saved, and are served entirely by Vinyl's simple storage methods. The same happens to an object whose Vary string is longer than 65535 bytes or whose `struct hogan_obj` cannot be allocated.

### Body reloads over the RAM size

A body read back from disk for a delivery is allocated even when dropping other bodies cannot make room for it, because Vinyl has already sent the response headers and a failure would truncate the response. That happens when every body is still waiting to be saved or being delivered, or when other allocations keep taking the room that was freed. Such a reload goes over the RAM size by its body size and counts in `c_overcommit`. `g_overcommit_bytes` shows how far RAM is currently over the RAM size. While it is above 0, every allocation drops enough bodies to cover the overshoot as well as itself, and frees reduce it too. The overshoot is about the bodies being delivered at the time. Ordinary fetch allocations still fail when RAM is full, and Vinyl then LRU-nukes whole objects. After a failed batch write hogan can no longer drop bodies, so reloads no longer go over the RAM size either; they fail as fetches do, and the response is truncated.

## Building and testing

Everything is built and tested inside Docker:

- `scripts/docker-test.sh` builds Vinyl and hogan and runs the VTCs in `tests/`.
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

## Counters

The `HOGAN.<name>.*` counters are described in `src/VSC_hogan.vsc`. The write-behind ones are `g_queue_items`, `g_queue_bytes`, `c_queue_wait` (saves that waited for room), `c_cancel`, `c_copy_wait` (frees that waited while the writer copied the body), `c_batch`, and for linger `c_batch_full`, `c_linger_timeout` and `c_linger_cut`, which say how each lingering batch ended. `c_overcommit` counts body reloads that went over the RAM size, and `g_overcommit_bytes` is how far over it RAM is now. `c_persist_fail` counts failed RocksDB writes and saves dropped because their save record could not be allocated.
