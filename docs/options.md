# Storage options

Pass Hogan to `vinyld` with `-s`:

```sh
-s <store-name>=hogan,<directory>,<ram-size>[,option=value...]
```

For example:

```sh
-s hogan=hogan,/var/lib/hogan,2G,memtable=32M,blockcache=64M,objects=1000000,disk=16G
```

- **Sizes (`<size>`):** Accept a byte count or binary suffix (`16777216` and `16M` both mean 16 MiB; `2G` means 2,147,483,648 bytes).
- **Counts (`<count>`):** Positive decimal integers without suffixes or separators (for example `objects=1000000`).
- **Booleans (`0|1`):** Accept `0` or `1`.

## All supported options

| Option | Default | What it controls |
|---|---|---|
| `objects=<count>` | No cap | Target number of cached objects across RAM and disk, such as `objects=1000000`. Hogan removes older objects via LRU to stay near this limit. See [Limiting object count](storage-limits.md#limiting-object-count-objects). |
| `disk=<size>` | No cap | Target disk usage for the database directory, such as `disk=16G`. Half is the live-data target; the other half leaves room for compaction and garbage collection. Not a hard filesystem quota. See [Limiting disk use](storage-limits.md#limiting-disk-use-disk). |
| `tags=<header>` | Disabled | Read comma-separated invalidation tags from this origin response header, such as `tags=X-Cache-Tags`. Requires the [tag VCL setup](disk-tags.md#configure-tags). |
| `reaper=on\|off` | `on` with `tags=` | Remove stale objects in the background after tag purges. Requires `tags=`. See [Background tag reaper](disk-tags.md#background-tag-reaper). |
| `tag_filter=<size>` | `32M` (when `tags=` is set) | Fixed RAM budget for the 3-partition 64-bit tag generation filter (`24` bytes to `4G`), or `0` to disable the filter and query `tag_gen` directly. Requires `tags=`. See [Sizing `tag_filter=`](disk-tags.md#sizing-tag_filter). |
| `readiness=legacy\|required` | `legacy` | When set to `required`, holds a restarting tagged child out of cached service until a trusted controller replays missed purges and reconciles it. Requires `tags=`. See [Tag recovery](tag-recovery.md). |
| `memtable=<size>` | RAM size ÷ 8, clamped to `16M`–`256M` | Size of each RocksDB body write buffer (up to three buffers, plus smaller metadata buffers). Uses memory outside the configured RAM size. See [RocksDB buffers](memory.md#rocksdb-buffers). |
| `blockcache=<size>` | `16M` | Shared RocksDB cache for metadata, index, and Bloom filter blocks. Blob bodies do not use a separate blob cache. See [RocksDB buffers](memory.md#rocksdb-buffers). |
| `sst_index=binary\|fixed\|partitioned` | `partitioned` | SST index and Bloom filter layout. `partitioned` uses two-level indexes and ~4 KiB partitioned Bloom filters across all column families; `fixed` applies them to `fixed` only; `binary` uses monolithic indexes and filters. See [RocksDB tuning](memory.md#rocksdb-tuning-and-direct-io). |
| `min_blob=<size>` | `0` | Smallest body record (including headers and ESI metadata) stored in a separate BlobDB file. `0` puts every body record in BlobDB. Must remain `0` when `disk=` is set. |
| `flush_threads=<count>` | `2` | RocksDB threads flushing memtables (`1`–`4`; compactions have three threads of their own). With `1`, small metadata flushes can stall behind a body flush. See [RocksDB tuning](memory.md#rocksdb-tuning-and-direct-io). |
| `small_memtable_div=<count>` | `4` | Divides `memtable=` to set the buffer size for `meta`, `fixed`, and `tag_gen` (`1`–`64`; two buffers each). Uses memory outside the configured RAM size. See [RocksDB buffers](memory.md#rocksdb-buffers). |
| `read_filter=<bits>` | `10` | Bloom filter bits per key in new SST files (`0`–`20`, `0` disables filters). Applied above the last level for object families and on all levels for `tag_gen`. Uses the `blockcache=` budget. See [RocksDB tuning](memory.md#rocksdb-tuning-and-direct-io). |
| `direct_reads=0\|1` | `1` | Read SST and blob files with direct I/O, bypassing the OS page cache. Set to `0` on filesystems without direct I/O support. |
| `direct_writes=0\|1` | `1` | Write SST and blob files during flushes and compactions with direct I/O (the WAL stays buffered). Set to `0` on filesystems without direct I/O support. |
| `blob_gc=0\|1` | `1` | Reclaim obsolete bodies from old blob files. `0` is for diagnosis only and lets disk usage grow indefinitely. Must remain `1` when `disk=` is set. |
| `gc_cutoff=<fraction>` | `0.25`; calculated with `disk=` | Fraction of the oldest blob files considered for garbage collection (`0` < value ≤ `1`). Larger values reclaim space sooner but rewrite more live data. See [Tuning `gc_cutoff=`](storage-limits.md#tuning-gc_cutoff). |
| `queue=<size>` | Smaller of `64M` and RAM size ÷ 8 | Limit on pending save-record bytes waiting for the background writer. Completed fetches wait when full. With `disk=`, also caps the largest savable object. See [Queued writes](persistence.md#queued-writes). |
| `linger=<microseconds>` | `1000` | Maximum wait before committing a short write batch (`0`–`1000000`; `1000` is 1 ms; `0` disables waiting). See [Queued writes](persistence.md#queued-writes). |

## Compatibility notes

- On filesystems without direct I/O support (such as some tmpfs mounts), set both `direct_reads=0,direct_writes=0` or RocksDB will refuse to open.
- Hogan refuses incompatible `disk=` settings at startup and reports the minimum target its reserve calculation allows. Treat that minimum as a startup floor, not a recommended operating size.
