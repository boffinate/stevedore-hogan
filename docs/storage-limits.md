# Object and disk limits

`objects=` limits the number of cached objects; `disk=` sets a target for database disk use. Both are off by default. The RAM size alone limits neither object count nor disk use.

Both targets can be exceeded temporarily while objects are busy. Removing an object for capacity makes its next request fetch from the origin. [RAM eviction](memory.md#eviction-and-reloading) instead keeps the saved object available on disk.

## How objects are removed

A new fetch makes room through Vinyl’s least-recently-used (LRU) eviction before its body arrives. This removes the whole object: Vinyl bookkeeping, the Hogan stub, resident data and, through a queued delete, its disk records. LRU order is approximate because accesses move objects only as often as Vinyl’s `lru_interval` allows.

Each fetch can remove at most `nuke_limit` objects, including RAM-driven removals; Vinyl’s default is 50. A removed object stops counting against Hogan’s caps immediately, although the expiry thread may free it later. `g_nuked_pending` counts that delay.

If every candidate is busy or the fetch reaches its removal limit, Hogan admits the new object and increments `c_cap_over`. Later fetches remove the excess as well as making their own room. Without later fetches, the cache can stay over target. Watch `g_cap_over_objects` and `g_cap_over_bytes`.

Capacity removals count in `c_cap_nuke_objects` or `c_cap_nuke_disk` and in Vinyl’s `MAIN.n_lru_nuked`. Subtract the two Hogan counters from the Vinyl total to identify RAM-driven removals.

## Limiting object count

Use a positive decimal integer, for example `objects=1000000`. The target includes resident objects, disk-only stubs and objects waiting to be saved. Private and hit-for-miss objects are excluded. `g_objects` is maintained even without a cap.

Object count matters because every disk-only object still needs memory. Earlier measurements used about 504 bytes per disk-only object, or 520–536 bytes with typical Vary values; a 3-million-object container used about 1.7 GiB. These are workload observations, not a capacity formula. See the [current allocation breakdown](memory.md#memory-per-object).

Allow additional memory for objects waiting to be freed, temporary cap overshoot, resident bodies and headers, RocksDB, tag history and Vinyl’s fixed costs.

## Limiting disk use

Use a size such as `disk=16G`. Hogan counts the database directory’s SST files, blob files, write-ahead log (WAL), MANIFEST and info logs. This is a target with reserve space, not a hard filesystem quota: RocksDB does not bound the output of one compaction in bytes.

`disk=` requires `min_blob=0`, `blob_gc=1` and a positive `memtable=`. Hogan also refuses settings that cannot leave room for garbage collection, or a target larger than the database’s allocated bytes plus available filesystem space. The startup error reports the limiting calculation. The accepted minimum is not a recommended operating size.

### Live data

Hogan keeps primary-record bytes (`g_live_bytes`) near half of `disk=`, called the *live target*. The other half accommodates obsolete data and compaction output. Purge history (`tag_gen`, which is not trimmed and grows with distinct purged tags) and other database files contribute to physical use and `g_disk_reserve` separately.

A new object immediately reserves its expected record size so concurrent fetches see each other’s demand. The estimate uses Content-Length when available, otherwise a moving average of recent saves. Vinyl removes Content-Length when gzip, gunzip or ESI changes the length. Queueing the save replaces the estimate with its actual size.

The object stops counting when removed, freed or found unsavable. Objects admitted while saves are stopped do not count unless saving resumes before their fetch finishes (`c_unsaved_resumed`). New fetches remove older objects when the live target is exceeded.

### Objects too large to save

With `disk=`, the largest saved object has record bytes no greater than the smaller of `queue=` and one eighth of the live target. This prevents one object displacing much of the cache and keeps in-flight saves within the reserve.

If Content-Length reveals the oversize object before allocation, Hogan refuses it and Vinyl uses Transient storage with TTL reduced to `shortlived` (`c_too_big`). If size becomes known only at fetch completion, the object remains unsaved in Hogan’s RAM (`c_late_too_big`) under the rules below.

Raising `queue=` can raise the largest saved object, but also increases the disk reserve and memory needed for pending writes. With no disk cap, a save larger than the queue limit can enter an empty queue alone.

### Physical disk use

About once a second, Hogan scans allocated filesystem blocks, not apparent file lengths, because RocksDB preallocates files. It stops admitting saves when the sum of these reaches `disk=`:

- The scan result, `g_disk_bytes`, plus writes since the scan.
- The reserve, `g_disk_reserve`.
- The new object’s record size.

`c_disk_full` counts refusals at creation; `c_late_disk_full` counts objects whose fetch was already running. A fetch waiting for queue room checks again before queueing. Saving resumes when enough space returns.

If a directory scan fails, Hogan logs the failure once and stops saves until a scan succeeds. `g_disk_bytes` retains its last successful value. Saves also stop when the filesystem has less free space than one body compaction needs, even if the directory is below target. In that case Hogan requests flushes only, since compaction could run out of space before deleting its input. Shortage logs are limited to once a minute, with another log when it ends. On ext4, blocks reserved for root do not count as available space.

### Objects that cannot be saved

Unsaved bodies cannot be evicted from RAM without losing their only copy. Hogan limits their retention to avoid deleting saved stubs, which frees no body memory, just to accommodate unsaved traffic.

Finished unsaved objects share a *keep budget* of one eighth of the RAM size. While they fit, they stay for at most Vinyl’s `shortlived` interval, normally 10 seconds from fetch completion, with no grace or keep (`c_unsaved_kept`). Otherwise they expire immediately (`c_unsaved_expired`). Requests already delivering an expired object can finish.

Objects created while saves are stopped also share an in-flight limit of one quarter of the RAM size, including finished unsaved objects. Each reserves Content-Length or an estimate of at least one chunk, growing as its body arrives. A new object exceeding the limit falls back to Transient (`c_unsaved_transient`); a growing body exceeding it fails the fetch (`c_unsaved_fail`). Gzip, gunzip and ESI responses generally lack a usable Content-Length and can hit this limit after admission.

ESI metadata is charged but cannot be refused, so it can exceed the limit. Objects discovered unsavable only at fetch completion can also temporarily exceed it until freed. Watch `g_unsaved_bytes`, `g_unsaved_fetch_bytes` and their combined high-water mark, `g_unsaved_peak`. Transient storage has no limit unless configured separately. Slow origins and clients keep objects in flight longer.

During a save stop, Hogan does not let ordinary allocations for newly admitted unsaved objects trigger Vinyl LRU removals. They evict saved resident data or fail. ESI data is an exception because a 304 copy cannot fail. Vinyl can log “LRU reached nuke_limit” and increment `MAIN.n_lru_limited` for these refusals.

If saving resumes before the fetch finishes, Hogan saves the object (`c_unsaved_resumed`). A failed or abandoned fetch admitted during a stop counts in `c_unsaved_dropped`. The accounting identity is:

```text
c_disk_full + c_stop_unsaved + c_unsaved_at_end
= c_unsaved_kept + c_unsaved_expired + c_unsaved_resumed
  + c_unsaved_transient + c_unsaved_dropped
```

`c_unsaved_at_end` counts objects admitted for saving but found unsavable at completion. Both unsaved gauges return to zero after those objects are freed. Unsaved objects count in neither `g_objects` nor `g_live_bytes` and cannot be restored.

With the default queue size, any object small enough to save fits the keep budget. If `queue=` exceeds one eighth of RAM, the largest unsaved objects always expire immediately. Refreshes also create new objects, replacing and deleting the old saved copy; a prolonged save stop can therefore shrink the persistent cache.

### New objects while the child stops

Vinyl tells Hogan early in a stop that the child is stopping, then waits for running requests to finish. Nothing is saved after that warning, so the responses fetched in that time are lost at the stop. They still reach their clients, and they take the same limited room as objects created while saves are stopped: the keep budget and the in-flight limit above, with nothing removed from Vinyl's LRU for them. `c_stop_unsaved` counts them.

Two cases differ from a disk-full stop of saves. A response without a Content-Length goes to Transient storage straight away: admitted on an estimate, its body could outgrow the limit and fail the fetch, which is an acceptable price for a full disk but not for a routine stop. And in a tagged store, `hogan.stale()` does not treat an object that Hogan itself expired for the budget as stale during a stop, because its own request would be restarted, fetch again and end in a 503 once it ran out of restarts. An unsaved object that is dying for any other reason, a purge among them, is stale as always. A URL purge that arrives after Hogan has expired the object leaves no mark on it, so the requests still holding it deliver it; no later request can find it.

An object whose fetch began before the warning and is still running after it is not saved either, and counts in `c_unsaved_at_end`. Its remaining body allocations may evict saved bodies from RAM but remove nothing from the LRU; one that finds no room fails its fetch (`c_stop_fetch_fail`). ESI data is the exception, as above.

Admitted the normal way, these objects would stay in RAM where eviction cannot reach them. A stop that waits under a stream of misses would fill the RAM size within seconds, and Vinyl would then remove saved objects from its LRU to make room, whose deletions the clean stop writes to disk.

Three things can still take a saved object away during a stop:

- A refresh. When an expired object is revalidated or fetched again after the warning, Vinyl replaces it with the new object, which is not saved, and the old record is deleted when the old object is freed, as during a disk-full stop of saves. After the restart that URL is fetched in full. Hogan cannot tell a replaced object from a purged one when it is freed, so it cannot keep the record.
- An allocation that was already under way at the instant of the warning. It may remove up to `nuke_limit` objects from the LRU.
- ESI data for an object whose fetch began before the warning, when it finds no room without removing something.

A tagged response that goes to Transient storage cannot be shared: it is marked dying before it becomes visible, and only the requests waiting for its fetch have it. If one of its tags was purged while it was being fetched—or if a reserved fetch cannot validate its tags because the store became uncertain/unready or a tag-history check failed—Hogan also marks it rejected, `hogan.stale()` is true for it, and a VCL that restarts on `hogan.stale()` fetches again (failing `begin_fetch()` with 503 if the store is uncertain), as for a rejected object in Hogan's own storage. Each purge crossed costs the request one restart; a request that uses up `max_restarts` this way gets Vinyl's 503, as it does for objects in Hogan's storage. A response without a reservation, or with the header repeated, unparseable or over the tag limits, is killed without rejection and delivered to its waiting requests unchecked so waiters do not loop on restarts. It applies whenever a tagged object reaches Transient storage, not only during a stop; a stop sends more of them there. A purge answered after the object was published, in the moment before its requests reach `vcl_deliver`, is not seen.

### Disk reserve

The reserve covers writes RocksDB may still make after saving stops:

- One body compaction: the larger of one tenth of the live target or `2.25 × gc_cutoff × live target`. Only one body compaction runs at a time because its level-zero files span the key range.
- One memtable flush and all remaining buffers: three body buffers, two `meta` buffers and two `fixed` buffers. The latter buffers are each a quarter of `memtable=`. The calculation follows `small_memtable_div=` and the experimental `body_memtables=` when they are set.
- Current SST bytes for compactions of `meta`, `fixed` and `tag_gen`. Tag metadata varies by object, so a fixed per-object estimate would undercount.
- Two `queue=` allowances, for queued saves and the batch being written.
- WAL space margin of `10 × memtable` (the configured limit is `4 × memtable`, though ordinary writes skip the log so the log stays almost empty).
- With tags enabled, two history buffers totalling half of `memtable=`, plus the 16 MiB pending-publication allowance.

Deletes, metadata updates and bans continue even when saving stops because they record actions Vinyl has already taken. Ordinary deletion writes about 100 bytes per object; tag-purge acknowledgement does not itself delete all matching objects.

At `memtable=16M,queue=16M`, the settings-only reserve is 272 MiB before compaction allowances, with tags disabled. Hogan’s startup calculation also allows for an empty database and a full cache’s file overhead. It deliberately counts some WAL space more than once to retain margin. See the measurements below for the basis and limits of that estimate.

### Freeing space after deletes

With `reaper=on`, Hogan removes invalidated objects in the background. With `reaper=off`, it removes them lazily on lookup, expiry or eviction. Outstanding readers can delay their final free and disk-record deletion.

Deletion removes logical records first. SST entries disappear at compaction; obsolete bodies disappear when blob garbage collection rewrites their files. A successful purge is not a disk-space acknowledgement.

Body compaction normally follows four memtable flushes. Deletes alone may not fill a buffer, so Hogan requests a flush of every column family and a body compaction in two cases:

- While saving is stopped. It includes the bottom level even if the flush wrote nothing.
- After deletions when no object has been saved for 30 seconds, the previous request was at least 30 seconds ago, and directory use exceeds live bytes plus the reserve. Loader deletions count too.

Only one forced request runs at a time, initially at least 5 seconds apart. If saving remains stopped and a request frees less than one memtable, the gap doubles up to 320 seconds. It resets to 5 seconds when enough space is freed or saves resume. `c_disk_compact`, `c_disk_compact_stopped` and `g_disk_compact_gap` show this work.

If two forced requests in a row free too little and the gap reaches 20 seconds, each new object refused for disk pressure also removes one least-recently-used object (`c_cap_nuke_stuck`). This creates garbage when a nearly full directory otherwise has nothing to reclaim. Enough removals to represent about one memtable reset the gap to 5 seconds. This fallback stops when saves resume and is disabled during scan failures or filesystem-space shortages. With `nuke_limit=0`, it cannot run and saves can remain stopped indefinitely.

With `disk=`, RocksDB keeps four info logs, each limited to `disk ÷ 256`, clamped to `1M`–`64M`. The MANIFEST rolls over at the same size.

## Blob garbage collection

`gc_cutoff=` selects the fraction of oldest blob files considered during a body compaction. Live bodies are copied out so obsolete files can be deleted. A larger fraction can reclaim garbage sooner but writes more live data and needs more reserve space.

Without `disk=`, the default is `0.25`. With a disk cap, it is:

```text
gc_cutoff = min(0.1, 4 × memtable / (disk / 2))
```

For `memtable=16M`, this gives `0.0625` at `disk=2G`, about `0.0139` at `disk=9G`, and about `0.005` at `disk=26G`. The factor of four matches the memtable flushes feeding one body compaction. The `0.1` ceiling limits compaction size at small disk targets.

An explicit cutoff must be greater than zero and at most one, and requires `blob_gc=1`. With `disk=`, reserve constraints also apply; values above about `0.36` are refused for any disk target. `g_gc_cutoff` reports the active fraction multiplied by 1,000.

`blob_gc=0` is diagnostic only and is refused with a disk cap. Without collection, a blob file can remain until every body in it is deleted, so long-lived objects can prevent space recovery indefinitely.

## Restarting with lower limits

Before restoring objects, the loader scans `meta` and `fixed` newest first to find those that fit the caps, then range-deletes older records. The scan counts only objects the loader would restore, by the same rules: an expired object, one carrying a tag purged since the save, one tied to a ban that no longer exists or one with an unreadable record takes no room, so a broad tag purge does not push live objects out. It restores the retained objects as stubs. `c_restore_capped` and the log report removals. Creation order replaces LRU order, which does not survive restart. The preliminary cap scan makes startup read metadata twice. A start after a clean stop skips it when the figures that stop recorded fit the limits of this start: see [skipping the capacity scan](persistence.md#skipping-the-capacity-scan). A lower limit than the last run's makes the start scan.

The first disk scan precedes new saves. If physical use still exceeds the target, saving starts stopped while flushes and compactions reclaim space. Partly live blob files may need several requests. Hogan does not increase the cutoff to reclaim everything at once: that could first rewrite all live bodies onto an already full disk.

After lowering `disk=`, the filesystem still needs room for one body compaction. Otherwise Hogan requests flushes only until space becomes available. Also allow for the origin refills after a start that the manager killed because the restore outlasted its wait, which empties the store at the next start: see [restart](persistence.md#restart).

## Earlier sizing measurements

These observations explain reserve choices. Most predate tags and do not establish capacity under tagged churn or on another device.

- At `disk=2G` and `disk=9G`, measured directory use stayed below 0.75 of the target and directory plus reserve below 0.89. A separate small-target test on tmpfs did not fill the filesystem. Another `disk=2G`, `128M` RAM churn run reached about 0.93 including reserve without stopping saves.
- The startup minimum was about `1099M` with a `128M` RAM size in untagged tests. It is `1125M` now that the `meta` and `fixed` buffers are a quarter of `memtable=`. `disk=2G` was the smallest tested operating size at that RAM setting that sustained the measured churn. Smaller accepted sizes could still stop saving.
- Directory use under churn was 1.1–1.5 times live bytes, higher just after fill. A full cache without garbage reached 1.17 times live bytes at `disk=2G`, and 1.20 at `disk=768M` while metadata retained WAL files. The startup estimate uses 1.17 with additional margin; its measurements used roughly 200 KB objects.
- With `memtable=16M`, WAL allocation reached 152–155 MB while about 68 MB had been written. Empty-database WAL allocation measured 256 KiB, 2 MiB, 64 MiB and 282 MiB at memtables of `64K`, `512K`, `16M` and `256M`, respectively, alongside a 4 MiB preallocated MANIFEST and about 100 KiB of small files.
- At cutoff `0.25`, largest body compactions in three churn runs were 0.36, 0.41 and 0.544 times live bytes. Other observations were 0.048 at `0.0625`, 0.10–0.15 at `0.1`, 0.02–0.075 at `0.05`, and 0.017 at `0.02`. The earlier observed range at `0.25` began around 0.25.
- For 4.4 KB objects, process writes including WAL were 23.0 KB per inserted object at cutoff `0.25` with 1 GB live data, compared with 5.3 KB at cutoff `0.05` with 1.1 GB live data and 10.3 KB at 2.3 GB. These different cache sizes are not a controlled comparison.
- At the calculated default cutoffs, `disk=2G` and `disk=9G` sustained the tested hot set, read at twice the insertion rate, at 1.1–1.5 times live bytes. That study did not measure cutoffs below `0.0139`.
- With saving stopped, a `512M` RAM size and about 64 concurrent chunked bodies of 2–4 MB, 15 of 768 fetches failed at the unsaved-object limit. A quarter of that RAM size holds roughly forty 3 MB bodies before accounting for finished unsaved objects.
