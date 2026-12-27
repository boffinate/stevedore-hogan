# Persistence and restart

Hogan saves completed cacheable objects to RocksDB asynchronously through a background queue. An HTTP response to a client does not mean the object is already flushed to disk. For tag-purge guarantees, see [What a successful purge means](disk-tags.md#what-a-successful-purge-means).

For the lifecycle diagram of clean stops vs crashes, see [How Hogan works](how-hogan-works.md#clean-stops-crashes-and-restarts).

## Queued writes

Saves, metadata updates (TTL/ban changes), and deletes share one ordered in-memory queue. A single background writer commits them to RocksDB in batches (up to 256 mixed records, or 2,048 metadata-only records).

- `queue=` caps pending save-record bytes. A finished fetch whose save does not fit in the queue is not saved: the object is served from RAM like any other, but it is gone after a restart, and once evicted its next request goes to the origin (`c_queue_full`). The fetch does not wait for room. This avoids holding a worker and a finished body until the writer makes progress. Capacity removals happen when the new object is admitted; refusing its save does not restore an earlier saved victim.
- Without `disk=`, a save larger than `queue=` can enter an empty queue. With `disk=`, the complete record must fit both `queue=` and one sixteenth of the disk target.
- Deletes, metadata updates and ban lists always queue, and do not count against `queue=`.
- If `c_queue_full` rises, saves are arriving faster than the writer accepts them. A larger `queue=` can absorb short bursts; sustained overload needs fewer new objects or more writer capacity.
- `linger=1000` (default 1 ms) lets the writer wait briefly to build a fuller batch. Shutdown or a save turned away for a full queue ends the wait early.
- If an object is freed before its queued save starts, Hogan cancels the save without writing (`c_cancel`).

### Sizing for large objects

Hogan holds the complete fetch in RAM before queuing a save. Include headers, metadata and piece keys when sizing the queue. A 100 MiB response needs more than 100 MiB of queue space. For example, `-s hogan=hogan,/var/lib/hogan,512M,disk=8G,queue=128M` can save one such object. Allow more RAM and queue space for simultaneous fills, and check the disk reserve at startup. Splitting saved bodies improves reads without increasing the maximum save size.

With `disk=`, a known length over the limit goes to Transient storage. A response that grows past the limit during the fetch may stay in RAM without a disk copy. See [Object and disk limits](storage-limits.md).

## What survives a stop or crash

A store is restored **only after a clean stop**. Any crash, forced kill, timeout, or unhandled write error leaves `hogan.open` in the database directory, and the next start empties the store.

| Event | What happens on next start |
|---|---|
| Clean stop with healthy storage | Writer drains the queue, flushes every column family, removes `hogan.open`. Next start restores all objects and bans. |
| Process crash, `kill -9`, panic, or power loss | `hogan.open` remains. Next start moves old files into `hogan-wiped.*`, deletes them in the background, and starts empty (`g_unclean_wipe=1`). |
| Start killed by manager timeout | `hogan.open` remains. Next start empties the store. |
| Stop killed by manager or systemd timeout | `hogan.open` remains. Next start empties the store. |
| Stop while writes are failing or flush fails | Remaining batches are abandoned; `hogan.open` remains. Next start empties the store. |

Why wipe instead of replaying a WAL? A crash loses deletes, URL purges, bans, and TTL updates sitting in Hogan's in-RAM queue. Reopening a crashed store could serve deleted or banned content. Skipping the WAL for ordinary writes avoids double writes to SSDs with zero loss in safety.

Because renaming files into `hogan-wiped.*` takes one rename per file, starting empty is fast regardless of store size. Background deletion tracks remaining files in `g_wipe_files`; those files still count toward `disk=` until removed. Object IDs always resume above the highest ID the previous child could have issued (recorded inside `hogan.open`).

A running child holds a file lock on the database directory; a second child pointed at the same directory refuses to start rather than wiping a live store.

## Stopping a cache that is in use

When Vinyl stops, it closes listening sockets first, then waits for all active requests to finish before Hogan can flush. Existing HTTP keep-alive connections can keep sending requests on open sockets until Vinyl's manager kills the child after 60 seconds (`cli_timeout × 10 × 0.1 s`), wiping the store.

To stop cleanly without losing the cache:

1. Remove the node from your load balancer or DNS and wait for traffic to drop.
2. Close remaining client connections in VCL using `hogan.stopping()`:

   ```vcl
   sub vcl_deliver {
       if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
   }
   sub vcl_synth {
       if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
   }
   ```

3. Stop `vinyld` (via `vinyladm stop` or systemd). Give your service manager longer than Vinyl's own stop timeout (for example `TimeoutStopSec=90` instead of `docker stop`'s 10-second default).
4. Confirm the log shows `hogan: stopped cleanly; the next start restores the store`. After restarting, check `g_unclean_wipe=0`.

`hogan.stopping()` adds `Connection: close` when a response is sent, so a stop still waits for any in-flight slow origin fetch (`first_byte_timeout`, `between_bytes_timeout`) or slow client download. Raise `cli_timeout` above your slowest backend timeout (or lower backend timeouts) if clean stops must wait out slow fetches.

New objects fetched after the stop warning are served to clients but not saved (`c_stop_unsaved`); see [Unsaved objects during disk pressure or shutdown](storage-limits.md#unsaved-objects-during-disk-pressure-or-shutdown).

## Bans and write failures

Hogan writes new Vinyl bans right away under their own key. Full ban-list exports go through the writer queue at startup, shutdown, and after any failed ban-key write. If a ban-key write fails and the child stops before an export commits, the stop is marked unclean.

If an ordinary RocksDB batch write fails:

- The writer retries the same batch with exponential backoff from 1 ms to 1 s (`c_write_fail`, `g_write_failing`, `c_write_recover`).
- While writes are failing, new saves that find the queue full are refused (`c_persist_fail` rather than `c_queue_full`), and the objects stay in RAM [unsaved](storage-limits.md#unsaved-objects-during-disk-pressure-or-shutdown).
- Hogan does not reopen RocksDB automatically during a run. At shutdown, each pending batch gets one final attempt before being abandoned (marking the stop unclean).
- Failed background flushes or compactions increment `c_rocksdb_bg_errors` and log the RocksDB `LOG` path.

A failed tag-purge write does **not** retry. It fences the store and leaves the child running with an unclean marker after the returned error; an ordinary later crash remains subject to Vinyl's normal restart policy. Repair storage and deliberately restart before returning the store to service. See [Recovering from a purge write error](disk-tags.md#recovering-from-a-purge-write-error).

## Restart and sizing `startup_timeout`

After a clean stop, Hogan restores saved objects from `meta` and `fixed` synchronously before the child answers Vinyl's manager. Client ports stay closed until restoration finishes, so no client request, purge, or ban can race a half-restored cache. Because bodies are not read, restore time scales with **object count**, not total gigabytes on disk.

If restoration exceeds the larger of `startup_timeout` (default 0) and `cli_timeout` (default 60 s), Vinyl's manager kills the child and the next start empties the store. Hogan logs a warning whenever opening the store uses more than half of that limit.

Set `startup_timeout` to at least **600 seconds (10 minutes)** and set systemd's `TimeoutStartSec` higher:

```ini
# /etc/systemd/system/vinyld.service.d/hogan-startup.conf
[Service]
TimeoutStartSec=660
```

### Quick-reference startup timeout guide

| Store size | Untagged or sized `tag_filter=` | Capacity scan (2 passes) or saturated `tag_filter=` | Suggested `startup_timeout` |
|---|---|---|---|
| Up to 5M objects | ~15–25 s | ~40–100 s | `600` s (10 min floor) |
| 10M objects | ~35–50 s | ~80–200 s | `600`–`900` s |
| 30M objects | ~100–150 s | ~240–600 s | `1200`–`1800` s |

As a rule of thumb, budget at least **10 seconds per million objects** for untagged or well-sized tagged stores, or **20–40 seconds per million objects** if you have many tags per object, millions of purged tags in `tag_gen` (~0.4 s per million distinct purged tags), slower CPU cores, or expect a two-pass capacity scan. Always check the `hogan: restored ... in ... s` log line on your real hardware and keep `startup_timeout` at least 2× your measured restore time.

### Skipping the capacity scan (`hogan.closed`)

When `objects=` or `disk=` is set, a restart normally scans metadata twice (once newest-first to pick what fits, once to load). To avoid the extra pass on routine restarts, a clean stop writes `hogan.closed` with the on-disk object count, byte count, and RocksDB sequence number.

If those counts still fit the new start's limits and the sequence number matches RocksDB's latest sequence, Hogan skips the capacity scan (`g_restore_scan=1`). Lowering `objects=` or `disk=` forces the scan (`g_restore_scan=4`).

## Open-file limits

Each RocksDB memtable flush can add SST and blob files (a store with millions of objects can hold over a thousand files). Running out of file descriptors can fail new opens and stop writes.

At startup, Hogan raises the soft open-file limit (`RLIMIT_NOFILE`) to the hard limit and gives RocksDB half minus 64 descriptors, leaving the other half for Vinyl sockets. Ensure your service unit sets a generous `LimitNOFILE` (for example `65536` or higher) and check the startup log for open-file warnings.

## Format compatibility and multiple stores

- **One persistent store per child:** Two persistent Hogan stores in one `vinyld` child are unsupported because their startup restores share Vinyl's ban list.
- **Plan for a cold cache when switching formats.** Hogan uses format 6 with the same five column families (`default`, `meta`, `fixed`, `body`, `tag_gen`). On a healthy store after a clean stop, moving from format 5 to 6 or back clears incompatible objects of **all sizes** (`c_restore_skip`). Allow for extra origin traffic. Tag purge history survives. The format change leaves the ban records alone, but the engine can retire bans once no older objects remain. Never restore a snapshot that missed invalidations.
- **Experimental stores.** A format 6 store with a different piece size refuses to open. Start with its matching build or an empty directory. Unexpected column families or a nonzero legacy `tag_gen_floor` also require a fresh directory.
- **Changing `tags=`:** Enabling tags on an existing untagged database, changing the header name, or re-enabling tags clears cached objects before restoration while keeping ID ordering and purge history.
