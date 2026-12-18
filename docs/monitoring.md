# Monitoring

Hogan exposes counters as `HOGAN.<store-name>.*`. The full definitions live in `src/VSC_hogan.vsc`. Use counters together with Vinyl’s logs and RocksDB’s `LOG` in the database directory; a counter reset after child restart is not evidence that a fault was resolved.

## Writes and storage errors

| Signal | Meaning |
|---|---|
| `g_queue_items`, `g_queue_bytes` | Pending records and queued save-record bytes, including body, headers and metadata. Items include the batch being written; bytes leave the queue after the writer copies the saves into its batch, before the database write. |
| `c_queue_wait` | Completed fetches that waited for queue space. |
| `c_batch`, `c_batch_full`, `c_linger_timeout`, `c_linger_cut` | Batches and how their collection wait ended. |
| `c_cancel`, `c_copy_wait` | Saves cancelled before writing, including tagged objects expired or invalidated during copying; frees that waited while the writer copied an object. |
| `c_persist_fail` | Records never written, including allocation or copy failure, saves refused during a write outage and batches abandoned at stop. A save cancelled because its object went away counts in `c_cancel` instead. |
| `c_write_fail`, `c_write_recover`, `g_write_failing` | Failed write attempts, batches eventually recovered and whether the writer is retrying a failed batch. |
| `c_ban_fail`, `c_ban_export`, `c_ban_export_skip` | Failed new-ban writes, completed list exports and skipped exports. |
| `c_rocksdb_bg_errors` | Failed RocksDB flushes or compactions. Check the RocksDB log even if ordinary writes still succeed. |

`c_persist_bytes` and `c_reload_bytes` count body bytes, excluding the stored attribute prefix. See [persistence](persistence.md) for queue ordering and failure handling.

## RAM and reloads

| Signal | Meaning |
|---|---|
| `g_stub`, `g_ondisk` | Objects held only as stubs; saved objects whose bodies are only on disk, including those with resident headers. Stubs are included in `g_ondisk`. |
| `g_resident` | Saved objects whose bodies are resident in RAM. Together with `g_ondisk`, this counts the saved-object population. |
| `c_attr_evict`, `c_attr_reload`, `c_attr_reload_body` | Whole-object RAM evictions, stub reloads and reloads that included the body. The latter also count in `c_reload`. |
| `c_overcommit`, `g_overcommit_bytes`, `c_reclaim` | Reloads beyond the RAM target, current excess bytes and writer reclamation passes. |
| `c_placeholder`, `c_body_read_fail`, `c_reload_fail` | Failed header reloads turned into placeholders; failed body-only reloads; total reload failures. The first two also count in the total. |
| `c_stub_slim` | Vinyl asked to slim an object that was already a stub, freeing no body RAM. |
| `c_fail`, `c_fail_tries`, `c_fail_nofree` | Refused allocations; retries that freed too little; retries that freed nothing. Remaining `c_fail` events are allocation failures. |
| `c_fetch_over` | A fetch used space it had freed even though a concurrent allocation took that space first, temporarily exceeding the target. |

An eviction pass considers 64 objects, moving busy or unsaved objects to the back. An allocation allows up to sixteen passes that free nothing, or 1,024 objects, before giving up. Conditional fetches can keep old objects busy while the origin responds. See [memory sizing](memory.md).

## Capacity and RocksDB activity

`g_objects` and `g_live_bytes` count objects and primary-record bytes even without caps. With limits enabled, watch `g_cap_over_objects`, `g_cap_over_bytes` and `g_nuked_pending` for overshoot and delayed frees. Cap evictions count in `c_cap_nuke_objects` and `c_cap_nuke_disk`, as well as Vinyl’s `MAIN.n_lru_nuked`. Subtract the two cap counters from the Vinyl total to identify RAM-driven nukes.

For disk pressure, use `g_disk_bytes` with `g_disk_reserve`, filesystem availability, `c_disk_full`, `c_late_disk_full`, `c_too_big` and `c_late_too_big`. `c_disk_compact`, `c_disk_compact_stopped` and `g_disk_compact_gap` describe forced reclamation; `c_cap_nuke_stuck` counts its last-resort evictions. `g_gc_cutoff` reports the active cutoff multiplied by 1,000. The [capacity guide](storage-limits.md) explains these limits and the `g_unsaved_*` and `c_unsaved_*` counters for objects that cannot be saved.

A separate thread samples RocksDB about once a second:

- `g_rocksdb_compactions` and `g_rocksdb_flushes`: running jobs.
- `g_rocksdb_pending_bytes`: estimated compaction bytes remaining, summed across column families.
- `g_rocksdb_write_delayed` and `g_rocksdb_write_stopped`: whether RocksDB is slowing or stopping writes.

Request threads do not wait for those samples. Short jobs may not appear; the RocksDB log records their exact times.

## Tags and restoration

After a purge-history write error, Hogan fences the store and exits the child for manager replacement. The old child's `g_tag_uncertain` can disappear before it is sampled, and the exit can precede an update of `c_tag_purge_fail`. Watch the child error log and the manager's `MGT.child_stop` and `MGT.child_start` counters, then check the replacement's `g_unclean_wipe` and readiness using the [recovery procedure](production-readiness.md). A false `hogan.ready()` on a serving target still requires recovery. An increase in `c_tag_purge_fail` or `c_tag_purge_refused`, or an interrupted purge connection, means the caller still owes that target an invalidation. `g_tag_startup_unready` indicates startup quarantine.

`g_tag_history_high` records the highest purge generation and `g_tag_history_entries` estimates the distinct purged tag digests retained on disk in `tag_gen` (floored at the exact count scanned on open); neither gauge alone can detect a missing older generation. Watch `g_tag_filter_bytes`, `c_tag_digests_checked`, `c_tag_filter_skip`, `c_tag_gen_lookup`, `c_tag_gen_match` and `c_tag_gen_read_fail` to track tag-filter efficiency and exact RocksDB generation lookups: a falling skip rate (`c_tag_filter_skip / c_tag_digests_checked`) with low match rate (`c_tag_gen_match / c_tag_gen_lookup`) indicates filter saturation and suggests raising `tag_filter=`. Also watch `g_tag_pending_bytes`, `g_tag_purge_jobs` and tag save/purge counters for resource use. `g_tag_reject_held` counts objects stored outside Hogan that were rejected at publication and are still held for the requests that have them; it returns to zero at the next hit or purge after those requests finish.

`g_tag_registry_bytes` measures RAM allocated to the tag reaper’s registry. `c_reaper_pass` counts completed scans and `c_reaper_killed` counts removal requests, which can precede deletion. `c_reaper_overflow` counts passes that checked purge history because the pending tag list filled up. During these overflow scans (Mode B), read errors increment `c_tag_gen_read_fail` without changing the tag filter or lookup counters for cache hits.

`g_unclean_wipe=1` means this child found the marker of a stop that was not clean and started with an empty store; expect origin refills. `g_wipe_files` counts the old store's files still to delete in the background. `g_unclean=1` means something this child wrote may not be on disk, and the next start will empty the store. See [the marker](persistence.md#the-marker).

After a stop has begun, `c_stop_unsaved` counts the new objects that will not be saved and `c_stop_fetch_fail` the fetches that failed for want of room; neither should move at any other time.

Restore counts are final once `g_loaded=1`, which it is by the time the child serves: the store is restored before the child answers the manager. It means the loader ended, not that it succeeded. The log line `hogan: opening the store took ...` means a start used more than half of the time the manager allows it; raise `startup_timeout`. `g_restore_scan` says whether the capacity scan ran and why: 1 means a start with `objects=` or `disk=` skipped it because the last clean stop recorded a store that fits; 2, 3 and 4 mean it ran (see [skipping the capacity scan](persistence.md#skipping-the-capacity-scan)). Reconcile `c_restored`, `c_restore_skip`, `c_restore_newest` and `c_restore_capped` with logs, persistence errors and expected contents. A skipped record is not proof its deletion committed. Sampled counters cannot replace a [consistent stopped-store audit](cleanup-verifier.md).
