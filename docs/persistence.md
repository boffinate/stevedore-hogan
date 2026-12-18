# Persistence and restart

Hogan saves completed objects in the background. An HTTP response does not acknowledge a durable save. Tag purges use a separate write path; their successful acknowledgement has [different guarantees](disk-tags.md#what-a-successful-purge-means).

## Queued writes

Saves, metadata updates and deletes share an in-process queue. One writer commits them in order, normally up to 256 records in a RocksDB batch. A batch containing only metadata updates can hold up to 2,048 records. The loader waits when more than 4,096 metadata records are queued, preventing restoration from growing that backlog indefinitely. While writes are failing it does not wait: see [restart](#restart).

`queue=` limits pending save-record bytes. A completed fetch waits when there is no room, unless writes are failing. Deletes and metadata updates do not count against that byte limit. The writer can also hold a batch while new saves queue behind it.

With `linger=1000`, the writer waits up to 1 ms from the first record to collect a fuller batch. A save waiting for queue space, or shutdown, ends the wait. An object freed before its queued save starts is removed from the queue without being written (`c_cancel`). For tagged objects, expiry or a stale-hit check can also cancel a save while the writer copies it. Those saves count as cancellations, not persistence failures.

## What survives a stop or crash

The store is restored only after a clean stop. Anything else empties it at the next start.

| Event | Expected behaviour |
|---|---|
| Clean stop with healthy storage | The writer drains the queue, every memtable is flushed, and the next start restores everything. |
| Stop during a write failure | Batches still failing at the stop are given up. The stop is not clean, and the next start empties the store. |
| Process crash, `kill -9`, or a panic and the manager's restart | The next start empties the store. Every object is fetched again. |
| A start that outlasts the manager's wait | The store is restored before the child answers the manager. If that takes longer than the larger of `startup_timeout` and `cli_timeout`, the manager kills the child, and the next start empties the store. See [restart](#restart). |
| A stop that outlasts the manager's wait | Vinyl waits for running requests and fetches before Hogan can finish its stop. If the child has not exited after `cli_timeout` × 10 × 0.1 s (60 s by default), the manager kills it, and the next start empties the store. Clients that keep sending on connections they already have, a slow download, a pipe or a long streamed fetch at the stop is enough. Follow [stopping a cache that is in use](#stopping-a-cache-that-is-in-use). A service manager that kills sooner (`docker stop` waits 10 s) has the same effect. |
| Machine or storage power loss | The next start empties the store. |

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
- every column family's flush succeeded;
- every ban whose own key failed to write is in a ban list export that was written;
- no write during the run failed in a way Hogan does not retry: a purge's history write, or a loader that could not read or clean the store.

Once any of these fails, `g_unclean` is 1 and the log says the next start empties the store. Writes after the clean stop, when Vinyl frees objects on its way out, are each synced on their own; one that fails puts the marker back.

### The write-ahead log

Hogan writes nothing of ordinary runs to RocksDB's write-ahead log: saves, deletes, metadata updates, ban keys and purge history all wait in the memtables until a memtable fills and is flushed to table and blob files. Each body then reaches the disk once, in a blob file, instead of once in the log and again at the flush. A log would buy nothing a restart can use, because a start after anything but a clean stop empties the store.

A clean stop stops every Hogan thread that writes, the writer last, then flushes every column family and waits for each flush. A flush writes and syncs its table and blob files, syncs the directory and records the files in the MANIFEST. Only then does the marker go. A flush that fails, at the stop or earlier, keeps the marker, so the next start empties the store. Writes after the flush, which go through no Hogan thread, still use the log with a sync each (`wopt_sync`). Nothing else of the run is in the log, so at the next start RocksDB replays only those, on top of the flushed files.

What a crash loses is everything since each column family's last flush, and the marker makes a crash empty the store anyway, so nothing older is ever served from a store that lost newer writes. Because no write of the run waits for a log sync, a purge's acknowledgement means: the history is in RAM and in the memtable, every request from then on sees the purge, and after a clean stop it is on disk; any other end of the run empties the store.

When the store opens, Hogan synchronises the still-empty log once. Until some sync has covered the current log file, RocksDB synchronises the log's directory before every memtable flush, and without ordinary WAL writes nothing else ever does.

The memtables hold more on average than they would with the log, since no flush is forced by the log's size: each family keeps writing until its own buffer is full. The default family, which holds ban keys and the purge history's boundary keys, gets two buffers of an eighth of `memtable=`. See [memory](memory.md).

A start that finds `hogan.open` moves every file of the store, `hogan.closed` included, into a new subdirectory named `hogan-wiped.*`, opens an empty store, and deletes the moved files in a background thread. The info `LOG` files stay in place for diagnosis. Moving the files costs one rename per file, so start-up does not depend on the size of the store. `g_unclean_wipe` is 1 for the life of a child that started this way, and `g_wipe_files` counts the files still to delete. Until they are deleted they take disk space, and `disk=` counts them. A child that stops before deleting them all leaves the rest for the next start.

Object ids carry on above the highest id the previous run could have issued, which the marker records, so a number seen in a log or a response before the crash is not given to a new object.

The child holds a lock on the database directory from start to exit. A second child pointed at a directory in use refuses to start rather than empty a live store.

`g_queue_items` includes records in the writer’s batch until the write completes. Zero means that queue has drained at that observation; it does not establish that every application invalidation reached the cache.

## Bans

Hogan writes a new Vinyl ban immediately under its own key. Whole ban-list exports go through the queue at startup, shutdown and after a ban-key write fails. Exports follow earlier queued deletes and metadata updates. If a batch is abandoned during shutdown, a later export is skipped so it cannot shorten the ban list while older object records remain.

A failed new-ban write remains vulnerable to process loss until an export commits it; a stop before then is not clean. While ordinary writes fail, new ban writes fail too. Hogan retains only the queued export with the newest ban snapshot. An export replaces keys only through that snapshot’s newest ban, preserving bans added later. If Hogan cannot unambiguously identify that boundary among the last 1,024 reported bans, it skips the export and retains the stored list.

A deletion not yet queued when Vinyl takes its export snapshot is outside this ordering guarantee. See [storage restoration](storage-format.md#restoration) for the loader’s handling of saved ban references.

## Write failures

On failure, the writer retries the same batch with a delay that doubles from 1 ms to 1 second. It takes no later batch until that write succeeds. Logs report the failure and eventual recovery. Objects in the failed batch and saves queued behind it stay in RAM; older saved objects can still be evicted.

A new save that finds a full queue while writes are failing is refused instead of holding its fetch for the whole outage. `c_persist_fail` counts it, and the object joins the [unsaved-object budget](storage-limits.md#objects-that-cannot-be-saved). Deletes and metadata updates continue queuing without a byte limit, at 72 bytes per record before allocator overhead.

Some RocksDB errors remain latched until the database reopens, including a failed WAL creation. Hogan does not reopen the database while the child runs. At shutdown, each remaining batch gets one final attempt before Hogan abandons it and logs the number of lost records. The stop is then not clean, and the next start empties the store.

A tag purge's history write uses a separate writer and does not retry. If that write returns an error, Hogan fences cached service, marks the stop unclean and exits the child. Vinyl's manager replaces it with `auto_restart=on` (the default), and all Hogan stores in that child start empty. Connections can be interrupted, and `readiness=required` still needs reconciliation. See [automatic replacement and its limits](production-readiness.md#recovering-from-an-uncertain-write).

A failed flush or compaction can also stop writes. `c_rocksdb_bg_errors` samples RocksDB’s cumulative background-error count about once a second. Each rise produces a stderr and VSL error naming the database’s `LOG` file. The count resets when the child restarts. A rise alone does not prove writes have stopped: check `c_write_fail` and `g_write_failing` too. Foreground batch-write failures count in `c_write_fail`, not `c_rocksdb_bg_errors`.

An outage is not a sustainable RAM-only mode. Pending saves cannot be evicted, and unsaved responses have short lifetimes and limited memory. Continued pressure can produce misses and fetch failures. For tagged caches, an ambiguous purge write also blocks cached service; follow [deployment and recovery](production-readiness.md).

## Restart

After a clean stop, Hogan restores saved metadata as stubs and loads bodies on demand. Restart work therefore depends mainly on object count rather than body volume. With capacity limits enabled, a preliminary scan keeps the newest objects that fit. Bodies are not verified by that scan.

The store is restored while Vinyl opens it, before the child answers the manager. Vinyl's manager binds the client ports but leaves them closed to connections from the moment a child exits; the new child listens on them only once the manager has had its answer and sent `start`. So until the restore has ended, connections are refused and the child runs no CLI command: no request, URL purge, tag purge or ban can reach a store that is half restored, no stop can begin, and nothing reaches the origin. A load balancer sees the node as down for the length of the restore. In one measurement 6 million objects took about 40 seconds, 15 of them in the capacity scan, which a start after a clean stop skips when the store already fits its limits (see [skipping the capacity scan](#skipping-the-capacity-scan)).

The manager kills a child that has not answered within the larger of `startup_timeout` (0 by default) and `cli_timeout` (60 seconds by default). The marker is in place by then, so the next start empties the store. Set `startup_timeout` well above the restore time of the largest store you expect. If opening the store took more than half of that limit, the log says so, with both times: `hogan: opening the store took ... s, more than half of the ... s the manager waits for the child to start (the larger of startup_timeout and cli_timeout); raise startup_timeout, or a slower start will be killed and the store emptied`.

### Sizing the startup timeout

The 60-second default is small for a persistent store with millions of objects. Just as Varnish Cache's MSE4 advises raising the startup limit to 10 minutes and adjusting the systemd unit, set Vinyl's `-p startup_timeout=600` as a starting floor and raise the service manager's start timeout above it so systemd does not kill `vinyld` before Vinyl's own limit expires:

```ini
# /etc/systemd/system/vinyld.service.d/hogan-startup.conf
[Service]
TimeoutStartSec=660
```

As a rule of thumb, budget at least **10 seconds per million objects** for an untagged store or a tagged store with a properly sized `tag_filter=`, or **20–40 seconds per million objects** when budgeting for a two-pass capacity scan, many tags per object, or a saturated/disabled tag filter — with a **600-second (10-minute) floor**.

For larger stores, use the following formula (in seconds) to pick `startup_timeout`, then set `TimeoutStartSec` higher (for example `startup_timeout + 60` or `infinity`):

$$T_{\text{timeout}} \ge \max\!\Big(600,\; m \cdot \big(0.4\,K + s \cdot r \cdot N\big)\Big)$$

- $N$: maximum stored objects in millions (for example $N = 10$ for `objects=10000000`).
- $K$: expected lifetime count of distinct purged tags retained in `tag_gen`, in millions ($K = 0$ for untagged stores; scanning and seeding `tag_gen` measured about 0.39 s per million tags).
- $s$: pass count — $s = 1$ for a normal clean restart that skips the capacity scan, or $s = 2$ to cover a restart that runs the capacity scan (for example after lowering `objects=` or `disk=`, or if `hogan.closed` is unusable).
- $r$: single-core restore baseline in seconds per million objects per pass on fast NVMe (measured on a 4.2 GHz core with `tag_gen` cached in `blockcache=`):
  - $r \approx 3.2$: untagged store, or tagged store with no purge history;
  - $r \approx 4.5$: tagged store (~4 tags/object) with `tag_filter=` sized for churn;
  - $r \approx 8$: tagged store (~4 tags/object) with `tag_filter=0` or a saturated filter;
  - $r \approx 16$: tagged store (~12 tags/object) with `tag_filter=0` or a saturated filter.
- $m$: headroom and scale multiplier — use at least $m = 2$ up to a few million objects (the warning log fires at half of `startup_timeout`), and raise to $m = 3\text{–}4$ on slower CPU cores, stores above 10 million objects, or whenever uncompressed `tag_gen` (roughly 35 MiB per million keys) can outgrow `blockcache=` and force direct NVMe reads during restore.

Always check the `hogan: restored ... in ... s` log line after a real stop/start on your hardware and adjust `startup_timeout` if restore time approaches half the configured limit.

The restore does not wait for failing writes to resume. While batch writes fail and more than 4,096 metadata updates are queued, a restored object keeps its saved ban rather than being [moved to the newest one](storage-format.md#ban-references); its first lookup moves it.

`g_loaded=1` means the loader ended, including an empty store. It is 1 by the time the child serves. It does not mean restoration succeeded. Inspect the restore log, final counts and persistence errors. Loader metadata updates can still be queued after restoration ends; `g_queue_items=0` shows they have drained.

Hogan does not support two persistent Hogan stores in one child: their restoration can interfere through Vinyl’s shared ban list. See [storage format and compatibility](storage-format.md) before upgrades or rollback.

### Skipping the capacity scan

The capacity scan reads the metadata of every object a second time, so on a large store it is a large part of the start. A start skips it when the last clean stop recorded a store that fits the limits this start is given.

A clean stop writes the file `hogan.closed` in the database directory, after its last flush and before it removes the marker. The file holds three figures: how many objects have records on disk, the bytes they count against `disk=`, and RocksDB's sequence number at that moment. Hogan keeps the first two as it runs: it adds an object when the writer has written its save and takes it off when the writer has written its delete, and the loader starts them from what it restored. They are never lower than what the scan would count. The scan counts only objects with a fixed record, which only a save writes and only a delete removes. It also passes over expired objects, objects whose tag was purged and objects whose ban is gone, all of which the figures still include. An object nuked by Vinyl stays in the figures until it is freed and its delete is written, because until then its records are still on disk.

A start reads the file, removes it, and skips the scan when both:

- the object figure is at most `objects=`, and the byte figure at most the live bytes `disk=` allows (half of `disk=`), each where the limit is set, compared with the limits of this start, not those of the run that wrote the file;
- the sequence number is still RocksDB's latest, so that nothing has written to the store since. Every start writes to the store, so figures are used at most once, by the start straight after the stop that wrote them.

When it skips the scan, the scan would have cut nothing, so the start restores the same objects it would have restored after scanning. It runs the scan when a figure is over a limit; when there is no file, as at the first start; when the file cannot be read; when the last stop was not clean (the store is emptied anyway); or when the store was written after the file. A clean stop that cannot write the file logs `hogan: writing .../hogan.closed: ...; the next start with objects= or disk= runs the capacity scan`, and the next start scans. Objects that Vinyl frees after the stop are deleted after the file was written, so the figures are then higher than the store, and the sequence number no longer matches: the next start scans.

`g_restore_scan` says what happened: 0 without limits, 1 when the scan was skipped, 2 when there was no file, 3 when the figures could not be used, and 4 when a figure was over a limit. The restore log line ends with the reason and the figures, for example `...; cap scan skipped: at most 12 objects and 10803504 bytes at the last clean stop, within objects=0 and a live target of 11010048 bytes for disk=22020096 (0 is off)`.

## Open files

Each memtable flush can create another blob file. A previous 3-million-object cache with a `128M` RAM size had 801 blob files and 256 SST files. Too few file descriptors can make the next file open fail, including a new WAL, which can stop subsequent writes.

At startup, Hogan raises the soft open-file limit to the hard limit. It gives RocksDB half that limit minus 64 descriptors for files outside its table cache, leaving the other half for Vinyl sockets. Blob and table files share the bound; RocksDB closes least-recently-used files and reopens them as needed.

The startup log reports the process limit, RocksDB bound and file counts. It warns if the limit cannot be raised, leaves RocksDB fewer than 1,024 descriptors, or is already below the database’s file count.
