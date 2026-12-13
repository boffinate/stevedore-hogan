# Persistence and restart

Hogan saves completed objects in the background. An HTTP response does not acknowledge a durable save. Tag purges use a separate write path; their successful acknowledgement has [different guarantees](disk-tags.md#what-a-successful-purge-means).

## Queued writes

Saves, metadata updates and deletes share an in-process queue. One writer commits them in order, normally up to 256 records in a RocksDB batch. A batch containing only metadata updates can hold up to 2,048 records. The loader waits when more than 4,096 metadata records are queued, preventing restoration from growing that backlog indefinitely.

`queue=` limits pending save-record bytes. A completed fetch waits when there is no room, unless writes are failing. Deletes and metadata updates do not count against that byte limit. The writer can also hold a batch while new saves queue behind it.

With `linger=1000`, the writer waits up to 1 ms from the first record to collect a fuller batch. A save waiting for queue space, or shutdown, ends the wait. An object freed before its queued save starts is removed from the queue without being written (`c_cancel`). For tagged objects, expiry, a stale-hit check or background cleanup can also cancel a save while the writer copies it. Those saves count as cancellations, not persistence failures.

## What survives a stop or crash

The store is restored only after a clean stop. Anything else empties it at the next start.

| Event | Expected behaviour |
|---|---|
| Clean stop with healthy storage | The writer drains the queue, every memtable is flushed (with `wal=1`, the WAL is synced instead), and the next start restores everything. |
| Stop during a write failure | Batches still failing at the stop are given up. The stop is not clean, and the next start empties the store. |
| Process crash, `kill -9`, or a panic and the manager's restart | The next start empties the store. Every object is fetched again. |
| A stop that outlasts the manager's wait | Vinyl waits for running requests and fetches before Hogan can finish its stop. If the child has not exited after `cli_timeout` × 10 × 0.1 s (60 s by default), the manager kills it, and the next start empties the store. Clients that keep sending on connections they already have, a slow download, a pipe or a long streamed fetch at the stop is enough. Follow [stopping a cache that is in use](#stopping-a-cache-that-is-in-use). A service manager that kills sooner (`docker stop` waits 10 s) has the same effect. |
| Machine or storage power loss | The next start empties the store, whatever `wal=` and `sync=` say. |

The reason is the deletes and metadata updates a crash can lose: a lost delete would restore a purged, banned or evicted object, and a lost metadata update would restore an older TTL or ban time. Starting empty costs origin traffic, but nothing removed before the crash is served again.

### Stopping a cache that is in use

A stop closes the listening sockets first, so no new connection arrives. Vinyl then tells Hogan that the child is stopping and waits until no request is running. Connections that are already open stay open: a client that sends its next request straight after each response keeps the child busy, the wait never ends, and after 60 seconds the manager kills the child. The store is then emptied at the next start.

To stop without losing the store:

1. Take the cache out of rotation. Stop sending it traffic at the load balancer or in DNS, and wait until requests have fallen away. This is the step that matters most; the rest covers the clients that remain.
2. Have the VCL close connections once the stop has begun. `hogan.stopping()` is true from the moment Vinyl warns the store:

   ```vcl
   sub vcl_deliver {
       if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
   }
   sub vcl_synth {
       if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
   }
   ```

   Each connection then gets one more response, marked `Connection: close`, and is closed. With clients reading and missing back to back, this ended the wait within one to four seconds in tests.
3. Stop the child (`vinyladm stop`, or stop the service). Give the service manager more time than the stop can take: at least the manager's 60 seconds.
4. Check the log for `hogan: stopped cleanly; the next start restores the store`. After the next start, `g_unclean_wipe` must be 0.

The header acts only when a response is sent, so it does not end a request that is already waiting. A fetch from an origin that has stopped answering holds its request until `first_byte_timeout` or `between_bytes_timeout` runs out, 60 seconds each by default, and the manager waits 60 seconds too. In tests with the default timeouts such a stop ended cleanly, but in the closest case only about half a second ahead of the kill; with `first_byte_timeout=70` the child was killed, and with `cli_timeout=90` as well it stopped cleanly after 69 seconds. A client downloading slowly holds its request until it has the whole body. If a stop must survive either, raise `cli_timeout` so that the manager waits longer than the slowest request can take, or lower the backend timeouts.

New responses fetched after the warning are delivered but not saved: see [new objects while the child stops](storage-limits.md#new-objects-while-the-child-stops). What was saved before the warning is restored, with the exceptions listed there: chiefly an expired object that is refreshed during the stop.

### The marker

While a child has the store open, the database directory holds a file named `hogan.open`. Hogan writes it, with a sync of the file and the directory, before its first write of the run, and removes it at a clean stop. A stop counts as clean once:

- the writer has written everything queued, and gave up no batch;
- every column family's flush succeeded, or with `wal=1` the final sync of the WAL succeeded;
- every ban whose own key failed to write is in a ban list export that was written;
- no write or sync during the run failed in a way Hogan does not retry: a purge's history write, a WAL sync in background cleanup, a loader that could not read or clean the store.

Once any of these fails, `g_unclean` is 1 and the log says the next start empties the store. Writes after the clean stop, when Vinyl frees objects on its way out, are each synced on their own; one that fails puts the marker back.

### The write-ahead log

By default (`wal=0`) Hogan writes nothing of the run to RocksDB's write-ahead log: saves, deletes, metadata updates, ban keys, purge history and background cleanup's removals all wait in the memtables until a memtable fills and is flushed to table and blob files. Each body then reaches the disk once, in a blob file, instead of once in the log and again at the flush. A log would buy nothing a restart can use, because a start after anything but a clean stop empties the store.

A clean stop stops every Hogan thread that writes, the writer last, then flushes every column family and waits for each flush. A flush writes and syncs its table and blob files, syncs the directory and records the files in the MANIFEST. Only then does the marker go. A flush that fails, at the stop or earlier, keeps the marker, so the next start empties the store. Writes after the flush, which go through no Hogan thread, still use the log with a sync each. Nothing else of the run is in the log, so at the next start RocksDB replays only those, on top of the flushed files.

What a crash would lose is everything since each column family's last flush, but the marker makes a crash empty the store anyway, so nothing older is ever served from a store that lost newer writes. Because no write of the run waits for a log sync, a purge's acknowledgement means: the history is in RAM and in the memtable, every request from then on sees the purge, and after a clean stop it is on disk; any other end of the run empties the store.

When the store opens, Hogan synchronises the still-empty log once (`wal_sync_once=1`). Until some sync has covered the current log file, RocksDB synchronises the log's directory before every memtable flush, and without the log nothing else ever does.

The memtables hold more on average than they would with the log, since no flush is forced by the log's size: each family keeps writing until its own buffer is full. The default family, which holds ban keys and the purge history's floor, gets two buffers of an eighth of `memtable=`. See [memory](memory.md).

`wal=1` puts the log back. Every write then goes to the log first, a clean stop syncs the log in place of the flushes, a tag purge syncs its own batch before it is acknowledged, and `sync=1` syncs every ordinary batch as well. The default family keeps RocksDB's own 64 MiB buffer size, and the log's size limit flushes it long before that. The marker still makes any other end of the run empty the store, so the log changes how much is written to the disk, not what a restart restores. `sync=1` needs the log and is refused at start without `wal=1`; `wal_sync_once=1` is refused with it. `wal=` and `sync=` are kept for now so that the two write paths can be compared, and are due to be removed.

A start that finds `hogan.open` moves every file of the store into a new subdirectory named `hogan-wiped.*`, opens an empty store, and deletes the moved files in a background thread. The info `LOG` files stay in place for diagnosis. Moving the files costs one rename per file, so start-up does not depend on the size of the store. `g_unclean_wipe` is 1 for the life of a child that started this way, and `g_wipe_files` counts the files still to delete. Until they are deleted they take disk space, and `disk=` counts them. A child that stops before deleting them all leaves the rest for the next start.

Object ids carry on above the highest id the previous run could have issued, which the marker records, so a number seen in a log or a response before the crash is not given to a new object.

The child holds a lock on the database directory from start to exit. A second child pointed at a directory in use refuses to start rather than empty a live store.

`g_queue_items` includes records in the writer’s batch until the write completes. Zero means that queue has drained at that observation; it does not establish that every application invalidation reached the cache.

## Bans

Hogan writes a new Vinyl ban immediately under its own key. Whole ban-list exports go through the queue at startup, shutdown and after a ban-key write fails. Exports follow earlier queued deletes and metadata updates. If a batch is abandoned during shutdown, a later export is skipped so it cannot shorten the ban list while older object records remain.

A failed new-ban write remains vulnerable to process loss until an export commits it; a stop before then is not clean. While ordinary writes fail, new ban writes fail too. Hogan retains only the queued export with the newest ban snapshot. An export replaces keys only through that snapshot’s newest ban, preserving bans added later. If Hogan cannot unambiguously identify that boundary among the last 1,024 reported bans, it skips the export and retains the stored list.

A deletion not yet queued when Vinyl takes its export snapshot is outside this ordering guarantee. See [storage restoration](storage-format.md#restoration) for the loader’s handling of saved ban references.

## Write failures

On failure, the writer retries the same batch with a delay that doubles from 1 ms to 1 second. It takes no later batch until that write succeeds. Logs report the failure and eventual recovery. Objects in the failed batch and saves queued behind it stay in RAM; older saved objects can still be evicted.

A new save that finds a full queue while writes are failing is refused instead of holding its fetch for the whole outage. `c_persist_fail` counts it, and the object joins the [unsaved-object budget](storage-limits.md#objects-that-cannot-be-saved). Deletes and metadata updates continue queuing without a byte limit, at 120 bytes per record before allocator overhead.

Some RocksDB errors remain latched until the database reopens, including a failed WAL creation. Hogan does not reopen the database while the child runs. At shutdown, each remaining batch gets one final attempt before Hogan abandons it and logs the number of lost records. The stop is then not clean, and the next start empties the store.

A failed flush or compaction can also stop writes. `c_rocksdb_bg_errors` samples RocksDB’s cumulative background-error count about once a second. Each rise produces a stderr and VSL error naming the database’s `LOG` file. The count resets when the child restarts. A rise alone does not prove writes have stopped: check `c_write_fail` and `g_write_failing` too. Foreground batch-write failures count in `c_write_fail`, not `c_rocksdb_bg_errors`.

An outage is not a sustainable RAM-only mode. Pending saves cannot be evicted, and unsaved responses have short lifetimes and limited memory. Continued pressure can produce misses and fetch failures. For tagged caches, an ambiguous purge write also blocks cached service; follow [deployment and recovery](production-readiness.md).

## Restart

After a clean stop, Hogan restores saved metadata as stubs and loads bodies on demand. Restart work therefore depends mainly on object count rather than body volume. With capacity limits enabled, a preliminary scan keeps the newest objects that fit. Bodies are not verified by that scan.

`g_loaded=1` means the loader ended, including an empty store. It does not mean restoration succeeded. Inspect the restore log, final counts and persistence errors. Loader metadata updates can still be queued after restoration ends; `g_queue_items=0` shows they have drained.

An orderly stop partway through restoration is clean, but can lose some cache contents at the next start: unvisited records may name a completed ban that shutdown retires. The next loader rejects those records and requests refetch from the origin. This does not revive an acknowledged tag invalidation, but it can increase origin load. A crash during restoration empties the store like any other.

### URL purges during restoration

Requests are served while the loader runs. Vinyl's own purge (`return (purge)`) removes what is in its hash at that moment, and an object the loader has not reached yet is not there: without help the purge is answered, and the loader then restores the old copy. A tag purge does not have this gap, because the loader checks each record's tags against the purge history when it reaches it.

To close it, pass each purged URL to Hogan from `vcl_purge`:

```vcl
sub vcl_purge {
    if (!hogan.purged("hogan", req.hash)) {
        if (req.restarts == 0) { return (restart); }
        return (synth(503, "Purge again later"));
    }
}
```

While a load is unfinished, `purged()` remembers the hash, and the loader drops every record it finds for it, all variants included. Vinyl has already purged by the time `vcl_purge` runs, and the loader may have restored the object in between, so the first call for a request returns false and the VCL restarts: the purge then runs a second time, after the hash was remembered, and the second call returns true. The request must take the same path to `return (purge)` after the restart. A VCL that already restarts for other reasons needs its own way to tell the first call from the second, and a higher `max_restarts` if it comes close to the limit.

At most 65,536 purged URLs are remembered, 40 bytes each in a table of at most 5 MiB, and the table exists only until the load ends. Past that number `purged()` returns false on every call, and the VCL above answers the purger 503: that purge is not known to hold, and the purger must send it again, at the latest once `g_loaded` is 1. Requests that read are not affected. `c_load_purge_full` counts these refusals, `c_load_purge` the URLs remembered and `c_restore_purged` the records the loader dropped for them.

Each remembered URL is also written to the store, so that it holds if the child is stopped before the load ends: the next start reads them back before its loader runs. A load that runs to its end removes them. A copy fetched after the purge is not affected by it, in the same run or a later one.

Once the load has ended, `purged()` returns true on the first call and does nothing more. Only a request that was already under way when the load ended is restarted once.

Hogan does not support two persistent Hogan stores in one child: their restoration can interfere through Vinyl’s shared ban list. See [storage format and compatibility](storage-format.md) before upgrades or rollback.

## Open files

Each memtable flush can create another blob file. A previous 3-million-object cache with a `128M` RAM size had 801 blob files and 256 SST files. Too few file descriptors can make the next file open fail, including a new WAL, which can stop subsequent writes.

At startup, Hogan raises the soft open-file limit to the hard limit. It gives RocksDB half that limit minus 64 descriptors for files outside its table cache, leaving the other half for Vinyl sockets. Blob and table files share the bound; RocksDB closes least-recently-used files and reopens them as needed.

The startup log reports the process limit, RocksDB bound and file counts. It warns if the limit cannot be raised, leaves RocksDB fewer than 1,024 descriptors, or is already below the database’s file count.
