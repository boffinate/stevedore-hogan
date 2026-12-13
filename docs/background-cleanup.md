# Background cleanup after purges

A tag purge prevents reuse immediately after its acknowledgement, but the invalidated objects can still occupy RAM, disk and capacity slots. Tagged stores run a background walker to remove those objects without waiting for requests to find them.

The default is `walk=on` with `tags=`, and `walk=off` without tags. Append the option to the storage argument, for example:

```sh
-s hogan=hogan,/var/lib/hogan,2G,tags=X-Cache-Tags,walk=on
```

The historical [deployment qualification](qualification.md) ran without this walker. Its measurements do not establish the performance or capacity of the new cleanup modes.

## Choose a mode

| Setting | Behaviour |
|---|---|
| `walk=off` | No scan. Invalidated objects wait for a stale lookup, expiry or capacity eviction. |
| `walk=count` | Scan and report stale objects and history entries that could be retired. Change no objects or history and write nothing. |
| `walk=kill` | Remove invalidated objects. Keep all purge-history entries and skip the per-entry history review. |
| `walk=on` | Remove invalidated objects and retire history entries no object or active fetch needs. This is the default for tagged stores. |

`count`, `kill` and `on` require `tags=`. Purge acknowledgement still uses the normal history write; it does not wait for a walker pass. Keep the [VCL freshness checks](disk-tags.md#configure-tags) in every mode.

Full cleanup adds history review and durability checks to object removal. In return, it can prevent the history limit from invalidating unrelated older objects. Choose `kill` only if retaining every distinct purge until a capacity trim is acceptable. Full cleanup can still reach that trim when old fetches, readers or storage failures prevent retirement.

A pass reads saved tag metadata and the tag sets of pending saves, without loading object bodies. Removing an object marks it unusable; final memory release and deletion of its records wait until its last reader releases it. [Compaction and blob garbage collection](storage-limits.md#freeing-space-after-deletes) reclaim physical disk space later.

## Scheduling and backpressure

Purges trigger work, normally no sooner than 60 seconds after the previous pass. Slow scans lengthen the gap to at least twenty times the preceding pass’s working duration. That duration excludes deliberate scan sleeps, waits for writer/expiry backlogs and the writer fence, and waiting or yielding during history review. Scan pacing also excludes backlog waits, so backpressure does not generate additional sleep. Idle passes can back off further until new purge, kill or retirement activity occurs.

With `walk=on`, a pass that retires any history is followed by another after the usual gap, even without a new purge. Removing entries can move others behind the scan position, so that next pass checks them. When history first becomes more than half full, the next pass comes within one second. Further accelerated passes require the previous pass, including retries, to have retired an entry. A pass that makes no room returns to normal pacing. `kill` and `count` never accelerate for history occupancy.

Removal pauses when more than 4,096 records await the writer or more than 4,096 objects await Vinyl’s expiry thread. A pass gives up on a failing writer or after a total of 30 seconds spent pausing and waiting for its writer fence. Objects already removed remain removed. Each pass removes at most 4,096 stale objects found among pending tag sets; excess work is left for later passes and hit checks.

## Retiring purge history

`walk=on` can make room in the history table without raising the [history floor](disk-tags.md#history-limits), avoiding the unrelated refetches caused by trimming a full table.

An entry is eligible only when all these hold:

- Its purge preceded the pass.
- A complete scan of saved records and pending tag sets found no object carrying the tag with an ID older than that purge.
- No fetch that reserved an ID before the purge is still running.
- It is not the newest generation, which startup uses to validate the saved high-water mark.

The pass takes its saved-record snapshot and examines pending sets under the same ordering lock, so a save moving between them cannot escape both checks. Before retiring entries, it also waits for all writes queued at pass start, including earlier deletes. By default there is no log to synchronise, and the deletes and the removals reach disk together at the clean stop's flush, or the store is emptied; with `wal=1` the pass synchronises the WAL at this point. This prevents an old deleted object returning after a crash once its invalidation has been removed. A crash now empties the store at the next start in any case (see [the marker](persistence.md#the-marker)), so this ordering is a second line of defence. With `wal=1`, a failed synchronisation makes the next start empty the store, because after a failed `fsync` the kernel may have dropped writes that a later one would report as synced.

History removals are written before they are applied in RAM. They do not require their own WAL synchronisation: losing a removal in a crash restores an unnecessary purge entry, which is safe. A scan error, malformed record, tracking-limit overflow, uncertain history, stopped or failing writer, failed synchronisation or failed removal write prevents further retirement. A stopped pass keeps any removals it already completed.

Entries held only by a running fetch are checked again once a second without rescanning objects, until the fetch ends or a new pass starts. Every retry checks the current history again.

Unresolved stale objects, deferred queued kills and entries beyond the delayed-retry limit require another complete pass even when no new purge arrives. Ordinary remembered fetch dependencies continue using the delayed retry without requiring a full scan merely because the fetch is still running.

The history review holds the lock that orders fetch IDs and purges in short intervals, retiring at most 512 entries per write. After a hold that another thread waited for, it yields for three times that hold’s duration. If a purge grows the history table between holds, review restarts from its beginning. At the end, an underused table can be rebuilt smaller; see [history memory](memory.md#purge-history-memory).

## Monitor cleanup

Each pass logs a result. Normal completion uses a VSL `Debug` record, visible with `vsl_mask=+Debug`. A pass that cannot finish for an operational reason uses an `Error` record. Use the log to distinguish an incomplete scan from a completed pass that simply found nothing eligible.

| Signals | Interpretation |
|---|---|
| `c_walk_pass`, `g_walk_running`, `g_walk_last_ms` | Pass count, whether one is running, and last-pass wall time including pauses. |
| `g_walk_work_us`, `g_walk_wait_us`, `g_walk_paced_us` | Last-pass duration used to schedule the next pass, writer/expiry/fence waits, and deliberate scan sleeps, in microseconds. History-review waits are reported separately below. |
| `c_walk_scanned`, `c_walk_tagged` | Saved records read and how many had tags. |
| `c_walk_stale`, `c_walk_stale_floor`, `c_walk_stale_queued` | Stale objects found, including those covered only by the floor or found in pending saves. One object moving from queued to saved can be counted twice. |
| `c_walk_resolved`, `c_walk_unresolved`, `c_walk_killed` | Stale IDs found in the live registry, IDs no longer available there, and objects actually removed. An unresolved ID can already have expired, been freed or not yet reached the expiry thread. |
| `c_walk_queued_left`, `c_walk_kill_wait`, `c_walk_stopped` | Queued objects deferred, pauses for backlogs and passes stopped before completing their work. |
| `c_walk_not_cleared`, `c_walk_would_retire`, `c_walk_held_fetch` | Tags still needed by an old object, entries otherwise eligible for retirement, and entries held by active fetches. The last two remain zero in `kill` mode. |
| `c_walk_retired`, `c_walk_retired_late`, `c_walk_retries` | Entries removed, the subset removed by delayed retry, and retry count. |
| `c_walk_read_bytes` | RocksDB block bytes read outside its block cache. The scan does not populate that cache; OS page-cache reads may still contribute, so this is not necessarily device I/O. |

`g_walk_last_start_us` measures the initial hold of the ordering lock, not a timestamp. `g_walk_view_max_us` measures the longest reader-view lock hold. `g_walk_order_max_us` measures the longest history-review hold, including removal writes, but excludes the initial hold and delayed retries.

`g_walk_work_us`, `g_walk_wait_us` and `g_walk_paced_us` separate active pass work from writer or expiry waits and deliberate scan sleeps. `g_walk_history_us` is total history-review wall time; `g_walk_history_held_us` and `g_walk_history_paused_us` separate lock holds from deliberate pauses. The remainder is time waiting for the lock. These history-review gauges and `g_walk_order_max_us` stay zero with `walk=kill`, which skips that review.

For an independent check after stopping the store, pass the strongest cleanup mode it used to the [database verifier](cleanup-verifier.md#auditing-a-store-that-used-background-cleanup).
