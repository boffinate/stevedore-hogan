# Persistence and restart

Hogan saves completed objects in the background. An HTTP response does not acknowledge a durable save, and `sync=1` does not remove the time a save spends waiting in memory. Tag purges use a separate, synchronised write path; their successful acknowledgement has [different guarantees](disk-tags.md#what-a-successful-purge-means).

## Queued writes

Saves, metadata updates and deletes share an in-process queue. One writer commits them in order, normally up to 256 records in a RocksDB batch. A batch containing only metadata updates can hold up to 2,048 records. The loader waits when more than 4,096 metadata records are queued, preventing restoration from growing that backlog indefinitely.

`queue=` limits pending save-record bytes. A completed fetch waits when there is no room, unless writes are failing. Deletes and metadata updates do not count against that byte limit. The writer can also hold a batch while new saves queue behind it.

With `linger=1000`, the writer waits up to 1 ms from the first record to collect a fuller batch. A save waiting for queue space, or shutdown, ends the wait. An object freed before its queued save starts is removed from the queue without being written (`c_cancel`). For tagged objects, expiry, a stale-hit check or background cleanup can also cancel a save while the writer copies it. Those saves count as cancellations, not persistence failures.

## What survives a stop or crash

| Event | Expected behaviour |
|---|---|
| Clean stop with healthy storage | The writer drains the queue before exit. A write failure during shutdown can still lose records. |
| Process crash or `kill -9` | Finished write batches survive; saves, deletes and metadata updates still in memory are lost. A lost ordinary delete can restore a purged or evicted object; a lost metadata update restores its older TTL or ban time. |
| Machine or storage power loss | With `sync=0`, even recently written batches can be lost because the WAL has not been synchronised. `sync=1` synchronises each ordinary batch, subject to the storage system honouring synchronisation. Hardware durability needs separate testing. |

`g_queue_items` includes records in the writer’s batch until the write completes. Zero means that queue has drained at that observation; it does not establish that every application invalidation reached the cache. Acknowledged tag purges remain protected by their durable generation history even if ordinary object deletion is delayed or lost.

## Bans

Hogan writes a new Vinyl ban immediately under its own key. Whole ban-list exports go through the queue at startup, shutdown and after a ban-key write fails. Exports follow earlier queued deletes and metadata updates. If a batch is abandoned during shutdown, a later export is skipped so it cannot shorten the ban list while older object records remain.

A failed new-ban write remains vulnerable to process loss until an export commits it. While ordinary writes fail, new ban writes fail too. Hogan retains only the queued export with the newest ban snapshot. An export replaces keys only through that snapshot’s newest ban, preserving bans added later. If Hogan cannot unambiguously identify that boundary among the last 1,024 reported bans, it skips the export and retains the stored list.

A deletion not yet queued when Vinyl takes its export snapshot is outside this ordering guarantee. See [storage restoration](storage-format.md#restoration) for the loader’s handling of saved ban references.

## Write failures

On failure, the writer retries the same batch with a delay that doubles from 1 ms to 1 second. It takes no later batch until that write succeeds. Logs report the failure and eventual recovery. Objects in the failed batch and saves queued behind it stay in RAM; older saved objects can still be evicted.

A new save that finds a full queue while writes are failing is refused instead of holding its fetch for the whole outage. `c_persist_fail` counts it, and the object joins the [unsaved-object budget](storage-limits.md#objects-that-cannot-be-saved). Deletes and metadata updates continue queuing without a byte limit, at 120 bytes per record before allocator overhead.

Some RocksDB errors remain latched until the database reopens, including a failed WAL creation. Hogan does not reopen the database while the child runs. At shutdown, each remaining batch gets one final attempt before Hogan abandons it and logs the number of lost records. Previously committed objects remain recoverable; ordinary deletes lost during the outage can let objects reappear after restart.

A failed flush or compaction can also stop writes. `c_rocksdb_bg_errors` samples RocksDB’s cumulative background-error count about once a second. Each rise produces a stderr and VSL error naming the database’s `LOG` file. The count resets when the child restarts. A rise alone does not prove writes have stopped: check `c_write_fail` and `g_write_failing` too. Foreground batch-write failures count in `c_write_fail`, not `c_rocksdb_bg_errors`.

An outage is not a sustainable RAM-only mode. Pending saves cannot be evicted, and unsaved responses have short lifetimes and limited memory. Continued pressure can produce misses and fetch failures. For tagged caches, an ambiguous purge write also blocks cached service; follow [deployment and recovery](production-readiness.md).

## Restart

Hogan restores saved metadata as stubs and loads bodies on demand. Restart work therefore depends mainly on object count rather than body volume. With capacity limits enabled, a preliminary scan keeps the newest objects that fit. Bodies are not verified by that scan.

`g_loaded=1` means the loader ended, including an empty store. It does not mean restoration succeeded. Inspect the restore log, final counts and persistence errors. Loader metadata updates can still be queued after restoration ends; `g_queue_items=0` shows they have drained.

Stopping partway through restoration can lose some cache contents at the next start: unvisited records may name a completed ban that shutdown retires. The next loader rejects those records and requests refetch from the origin. This does not revive an acknowledged tag invalidation, but it can increase origin load.

Hogan does not support two persistent Hogan stores in one child: their restoration can interfere through Vinyl’s shared ban list. See [storage format and compatibility](storage-format.md) before upgrades or rollback.

## Open files

Each memtable flush can create another blob file. A previous 3-million-object cache with a `128M` RAM size had 801 blob files and 256 SST files. Too few file descriptors can make the next file open fail, including a new WAL, which can stop subsequent writes.

At startup, Hogan raises the soft open-file limit to the hard limit. It gives RocksDB half that limit minus 64 descriptors for files outside its table cache, leaving the other half for Vinyl sockets. Blob and table files share the bound; RocksDB closes least-recently-used files and reopens them as needed.

The startup log reports the process limit, RocksDB bound and file counts. It warns if the limit cannot be raised, leaves RocksDB fewer than 1,024 descriptors, or is already below the database’s file count.
