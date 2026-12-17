# Hogan

Hogan is a persistent storage backend (a *stevedore*) for [Vinyl Cache](https://vinyl-cache.org/). It keeps frequently used objects in RAM and saves completed cacheable objects to RocksDB on disk. When RAM fills, Hogan drops saved objects from memory and reads them back when needed. Saved objects and bans survive a clean stop and restart. After a crash, `kill -9` or power loss the next start empties the store, so that a purge, ban or eviction the crash cut short cannot bring back an old object.

Use Hogan when you want a cache larger than RAM and want to reuse cached content after a restart. The RAM size controls the memory used for cached bodies and headers; RocksDB buffers, object bookkeeping and Vinyl itself need additional memory.

Hogan also supports optional tag-based invalidation: an origin can label responses with tags such as `product-123`, and a purge invalidates every older object with that tag, including objects on disk. Tags are extensively tested and disabled by default. See [enabling tags](#enable-tags) for the requirements and [tag invalidation](docs/disk-tags.md) for the complete setup.

## Build

Hogan builds as a Vinyl extension, `libhogan.so`, with a companion VCL module, `libvmod_hogan.so`. It runs on unmodified Vinyl, including one installed from binary packages, and needs no patches to it. It must be built against the source of the exact Vinyl that loads it: Vinyl does not install the storage headers Hogan uses, and does not check an extension's version when it loads one.

Build and test inside Docker. The harness currently needs a prepared Vinyl source directory and a local base image; follow [building and testing](docs/building.md) to prepare them. Once prepared, run:

```sh
HOGAN_DEBUG=0 scripts/docker-test.sh
```

The production libraries are written to `.work/hogan-production/`. The build guide covers installation, runtime dependencies and the debug and sanitizer suites.

## Run

With the libraries installed under `/opt/hogan`, add Hogan to your normal `vinyld` command:

```sh
vinyld -f /etc/vinyl/default.vcl \
    -E /opt/hogan/lib/libhogan.so \
    -s hogan=hogan,/var/lib/hogan,2G
```

Here, the first `hogan` is the store name, the second selects the storage backend, `/var/lib/hogan` is the absolute database path, and `2G` allows 2 GiB for cached bodies and headers in RAM. The database directory must be writable by the cache process. This command sets no object-count or disk-space limit.

Use the companion VMOD to refetch an object when a disk read fails. Without these checks, the affected response can be a 503 or end with a truncated body. Add this to your serving VCL, merging it with any existing subroutines:

```vcl
import hogan from "/opt/hogan/lib/libvmod_hogan.so";

sub vcl_deliver {
    if (hogan.stale()) { return (restart); }
}

sub vcl_backend_refresh {
    if (hogan.stale()) { return (retry); }
}
```

Call `hogan.stale()` after any changes to `resp.status`, `ETag` or `Last-Modified` in `vcl_deliver`. It reads a body still on disk before headers are sent, so a failed read can trigger a refetch. See [read failures](docs/memory.md#read-failures) for details. Tag invalidation needs [additional VCL](docs/disk-tags.md#configure-tags).

One more call protects the store around a restart. `hogan.stopping()` lets the VCL close client connections once a stop has begun, without which a stop under traffic is killed after 60 seconds and the store is emptied. See [stopping a cache that is in use](docs/persistence.md#stopping-a-cache-that-is-in-use).

A start restores the whole store before the child answers Vinyl's manager. Vinyl listens on the client ports only after that, so until the restore has ended connections are refused and nothing reaches the origin. Set `startup_timeout` above the longest restore you expect, or the manager kills the start and the next one empties the store. See [restart](docs/persistence.md#restart).

## Enable tags

Tags require an origin header and VCL integration, so each store enables them explicitly:

1. Use a Hogan extension and Hogan VMOD built for the Vinyl that loads them, from the [Docker build](docs/building.md).
2. Choose a response header, such as `X-Cache-Tags`, have the origin populate it, and add `tags=X-Cache-Tags` to the store options. Preserve that header in the stored response.
3. Import the Hogan VMOD. Call `hogan.begin_fetch("hogan")` in `vcl_backend_fetch` before origin access, and `hogan.stale()` in both `vcl_hit` and `vcl_deliver`. Pass a request on its last restart, as [the canonical reference VCL](vcl/hogan_tags.vcl) and complete example do, so that repeated purges cannot leave it without restarts. Keep the `vcl_backend_refresh` disk-read check and `hogan.stopping("hogan")` connection-close checks shown above. Use your store name in place of `"hogan"`.
4. Configure an authorised purge route that calls `hogan.invalidate(store, tag)`. Acknowledge a purge only when the call succeeds. For production recovery, use `readiness=required` with a controller that retains invalidations, replays them and confirms readiness for each new child, following [deployment and recovery](docs/production-readiness.md).

Step 3 adds these subroutines to the VCL shown above (see [vcl/hogan_tags.vcl](vcl/hogan_tags.vcl) for the tested reference VCL):

```vcl
sub vcl_recv {
    # Place after the purge route. 4 is the default max_restarts.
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
```

The check in `vcl_recv` matters when purges are frequent. A response is rejected when a purge of one of its tags arrives during its fetch, and every request that receives it restarts. Vinyl answers a request with a 503 once its restarts run out. Passing the request on its last restart sends it to the origin and delivers the response without caching it. Keep the number equal to `max_restarts`.

Setting `tags=` alone is insufficient: tagged responses without a successful fetch reservation cannot be reused. The [complete VCL example](docs/disk-tags.md#configure-tags) adds a restricted purge route to these calls.

Enabling tags on an existing database clears cached objects before restoration, so plan for a refill from the origin. Tag history, pending memberships and background cleanup also need resources beyond the configured cache RAM size; see [tag storage and memory](docs/disk-tags.md#storage-and-memory).

## Options

Append comma-separated options after the RAM size, for example:

```sh
-s hogan=hogan,/var/lib/hogan,2G,memtable=32M,blockcache=64M,objects=1000000,disk=16G
```

Sizes accept a byte count or a binary suffix: `16777216` and `16M` both mean 16 MiB; `2G` means 2,147,483,648 bytes. Use these same forms for the RAM size and every option marked *size*. Counts such as `objects=1000000` use positive decimal integers without suffixes or separators. Boolean options accept `0` or `1`.

| Option | Default | What it controls |
|---|---|---|
| `memtable=<size>` | RAM size ÷ 8, clamped to `16M`–`256M` | Size of each RocksDB body write buffer, for example `memtable=32M`. Up to three buffers can exist, with smaller buffers for metadata (`small_memtable_div=`). This memory is additional to the RAM size. |
| `blockcache=<size>` | `16M` | Shared RocksDB cache for data, index and filter blocks, for example `blockcache=64M`. Blob bodies have no separate blob cache. |
| `sst_index=binary\|fixed\|partitioned` | `binary` | How RocksDB indexes its sorted table files. `fixed` uses two-level indexes for object metadata; `partitioned` uses them for all column families. All use the block-cache budget. See [index tuning](docs/memory.md#rocksdb-indexes-and-direct-io). |
| `min_blob=<size>` | `0` | Smallest stored body record put in a separate blob file. `0` puts every body record there. A record includes headers and ESI data as well as the body. Must remain `0` with `disk=`. |
| `tags=<header>` | Disabled | Read invalidation tags from this response header, for example `tags=X-Cache-Tags`. Requires the [tag VCL setup](docs/disk-tags.md#configure-tags). |
| `tag_history=<count>` | Object cap, or `1048576` if no cap | Maximum distinct purged tags remembered, for example `tag_history=2000000`. Trimming a full history also invalidates unrelated older objects. Memory grows with the history retained. See [history limits](docs/disk-tags.md#history-limits). |
| `readiness=legacy\|required` | `legacy` | With `required`, a tagged store cannot serve cached content after startup until a trusted controller confirms recovery. Requires `tags=` and the [recovery procedure](docs/production-readiness.md). |
| `walk=off\|count\|kill\|on` | `on` with tags; `off` without | Background cleanup after purges. `kill` removes invalidated objects; `on` also removes purge-history entries no object needs. `count` reports what a pass finds without changing the store. All active modes require `tags=`. See [background cleanup](docs/background-cleanup.md). |
| `sync=0\|1` | `0` | `1` synchronises the write-ahead log on every ordinary write batch. It needs `wal=1`: with the default `wal=0` there is no log to synchronise, and `sync=1` without `wal=1` is refused at start. Saves still wait in a memory queue first. A crash empties the store either way, so `1` buys nothing a restart can use. See [durability](docs/persistence.md). |
| `wal=0\|1` | `0` | `0` writes nothing of the run to RocksDB's write-ahead log, tag purges included: everything waits in the memtables, and a clean stop flushes them before it removes the marker. Bodies reach the disk once instead of twice. `1` writes everything to the log first, and tag purges synchronise it before reporting success. See [the write-ahead log](docs/persistence.md#the-write-ahead-log). |
| `wal_sync_once=0\|1` | `1` with `wal=0` | `1` synchronises the empty write-ahead log once when the store opens. RocksDB otherwise synchronises the log's directory before every memtable flush, for as long as the log has never been synchronised. Has no use with `wal=1`, where it is off and `1` is refused. |
| `flush_threads=<count>` | `2` | RocksDB threads that flush memtables, `1`–`4`. Compactions have three threads of their own. With one thread, a flush of a small buffer can wait behind a body flush long enough to stop writes. |
| `small_memtable_div=<count>` | `4` | The write buffers of object metadata and purge history are `memtable=` divided by this, `1`–`64`. Each of those column families can hold two buffers. This memory is additional to the RAM size; see [RocksDB buffers](docs/memory.md#rocksdb-buffers). |
| `read_filter=<bits>` | `10` | Bloom filter bits per key in new table files, `0`–`20`, except files in the last level. A read then skips most newer table files that do not hold its key. `0` writes no filters. The filters use the `blockcache=` budget. |
| `direct_reads=0\|1` | `1` | Read table and blob files with direct I/O, bypassing the operating system’s page cache. Use `0` on filesystems without direct I/O support. |
| `direct_writes=0\|1` | `1` | Use direct I/O for flushes and compactions. The write-ahead log remains buffered. Use `0` on filesystems without direct I/O support. |
| `blob_gc=0\|1` | `1` | Reclaim obsolete bodies from blob files. `0` disables collection for diagnosis and can let the database grow indefinitely. Must remain `1` with `disk=`. |
| `gc_cutoff=<fraction>` | `0.25`; calculated with `disk=` | Fraction of the oldest blob files considered for collection, for example `gc_cutoff=0.05`. Larger values can reclaim space sooner but rewrite more live data. See [garbage collection](docs/storage-limits.md#blob-garbage-collection) for the disk-cap default and restrictions. |
| `objects=<count>` | No cap | Target number of objects kept across RAM and disk, for example `objects=1000000`. Hogan removes older objects to make room. |
| `disk=<size>` | No cap | Target disk use for the database directory, for example `disk=16G`. Half is the live-data target; the rest allows for garbage and compaction. This is not a hard filesystem quota. See [disk limits](docs/storage-limits.md#limiting-disk-use). |
| `queue=<size>` | Smaller of `64M` and RAM size ÷ 8 | Limit on pending save-record bytes, for example `queue=32M`. Completed fetches wait when the queue is full. With `disk=`, this also limits the largest object saved. |
| `linger=<microseconds>` | `1000` | Maximum wait to collect a fuller write batch. `linger=1000` means 1 ms; `linger=0` disables the wait. Range: `0`–`1000000`. |

The parser also accepts two experimental options, `body_memtables=` and `read_pin_l0=`. They are for measurements only and may change or go. Their defaults are `3` and `0`, respectively; see [experimental switches](docs/experiments.md), which also explains the defaults of `wal=`, `wal_sync_once=`, `flush_threads=`, `small_memtable_div=` and `read_filter=`.

On a filesystem without direct I/O support, set both `direct_reads=0,direct_writes=0`. Hogan refuses incompatible `disk=` settings and reports the minimum disk target its reserve calculation allows. That minimum is a startup check, not a recommended operating size.

## Documentation and help

- [Building and testing](docs/building.md): prerequisites, installation and Docker test commands.
- [Memory sizing and disk reads](docs/memory.md): memory beyond the RAM setting, eviction and read failures.
- [Object and disk limits](docs/storage-limits.md): capacity, unsaved objects and space reclamation.
- [Persistence and restart](docs/persistence.md): what survives a clean stop, and why a crash or failed write empties the store.
- [Tag invalidation](docs/disk-tags.md): purge related responses without loading them all into RAM.
- [Background cleanup](docs/background-cleanup.md): remove invalidated objects and reclaim unneeded purge history.
- [Deployment and recovery](docs/production-readiness.md): prevent stale content after missed purges or storage errors.
- [Documentation index](docs/README.md): monitoring, storage format, audit tools and testing.

For bugs or questions, [open an issue](https://github.com/boffinate/stevedore-hogan/issues). Include your Hogan and Vinyl revisions, storage options, relevant logs and steps to reproduce. To contribute, start with the Docker tests in the build guide.
