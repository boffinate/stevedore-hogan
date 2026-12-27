# Monitoring

Hogan exposes counters and gauges under `HOGAN.<store-name>.*` (for example `vinylstat -f 'HOGAN.*'`). Full descriptions live in `src/VSC_hogan.vsc`.

Always read counters alongside Vinyl's logs and RocksDB's `LOG` file in the database directory. Counters reset when a child restarts.

## RAM and reloads

| Signal | Meaning |
|---|---|
| `g_bytes`, `g_space` | Bytes currently charged to Hogan's RAM cap, and remaining free bytes inside that cap. |
| `c_req` | Total RAM allocation requests served by Hogan. |
| `g_resident`, `g_ondisk`, `g_stub` | Saved objects with resident bodies (`g_resident`), saved objects whose bodies are on disk only (`g_ondisk`, including header-resident objects), and disk-only stubs (`g_stub`, subset of `g_ondisk`). |
| `c_evict`, `c_evict_bytes` | RAM body evictions and bytes freed from RAM (objects remain cached on disk). |
| `c_attr_evict`, `c_attr_reload`, `c_attr_reload_body` | Whole-object RAM evictions (headers + body), stub reloads, and reloads that fetched the body together with headers (also counted in `c_reload`). |
| `c_reload`, `c_reload_bytes` | Successful body reloads, including streamed reads, and bytes read for them. |
| `c_stream`, `c_stream_bytes`, `c_stream_publish` | Deliveries from disk in pieces, payload bytes handed to the delivery filter and complete bodies kept in RAM. |
| `c_stream_fail`, `c_stream_park_fallback` | Transfers interrupted by read failures and attempts to prepare a full body when Hogan could not hold the first piece separately. |
| `g_stream_parked`, `g_stream_ahead`, `g_stream_ahead_limit` | First pieces awaiting delivery, outstanding speculative reads and the store limit on those reads. The first two return to zero when requests finish. |
| `c_stream_ahead`, `c_stream_ahead_busy`, `c_stream_ahead_limited` | Pieces used from idle workers and attempts declined for lack of a worker or a free slot. A refusal leaves the delivery free to read on demand. |
| `g_idle_bytes`, `c_idle_reuse` | Bytes in reusable piece buffers within `g_space`, and allocations served from them. |
| `c_overcommit`, `g_overcommit_bytes`, `c_reclaim` | Reloads that temporarily exceeded the RAM cap, current excess bytes, and background reclamation passes. |
| `c_placeholder`, `c_body_read_fail`, `c_reload_fail` | Failed header reloads turned into 503 placeholders, failed body-only reloads, and total reload failures (includes the first two). |
| `c_stub_slim` | Times Vinyl asked to slim an object that was already a disk-only stub (freed 0 body RAM). |
| `c_fail`, `c_fail_tries`, `c_fail_nofree`, `c_fetch_over` | Refused allocations, eviction passes that freed too little or nothing, and fetches that temporarily exceeded the RAM cap after concurrent allocations took newly freed space. A fetch that finds no RAM is not given room by Vinyl's LRU: it shows in `c_fail` and in Vinyl's `MAIN.n_lru_limited`. |

See [Memory sizing and disk reads](memory.md).

## Writes, queues, and storage errors

| Signal | Meaning |
|---|---|
| `g_queue_items`, `g_queue_bytes` | Pending queue records (including active batch) and queued save-record bytes (released once copied into the writer batch). |
| `c_queue_full` | Finished fetches whose save was turned away because `queue=` was full. Each object stays in RAM unsaved and is gone after a restart. A steady rise means the writer cannot keep up: raise `queue=` (it should hold several of the largest bodies) or look at the disk. |
| `c_persist`, `c_persist_bytes` | Objects saved to RocksDB and body bytes written (excluding attribute prefix). |
| `c_meta_update`, `c_meta_skip`, `c_delete` | Metadata-only updates written, redundant updates skipped, and object deletes written. |
| `c_batch`, `c_batch_full`, `c_linger_timeout`, `c_linger_cut` | Writer batches committed and how each linger wait ended. |
| `c_cancel`, `c_copy_wait` | Queued saves cancelled before writing, and object frees that waited while the writer copied the object. |
| `c_persist_fail` | Records never written (allocation/copy errors, saves refused during write outages, or batches abandoned at stop). |
| `c_write_fail`, `c_write_recover`, `g_write_failing` | Failed RocksDB batch writes, recovered batches, and whether the writer is currently retrying a failed batch. |
| `c_ban_fail`, `c_ban_export`, `c_ban_export_skip` | Failed new-ban key writes, completed full ban-list exports, and skipped exports. |
| `c_rocksdb_bg_errors` | Cumulative RocksDB background flush or compaction errors. Check the database `LOG` file whenever this rises. |

See [Persistence and restart](persistence.md).

## Capacity, unsaved objects, and RocksDB gauges

| Signal | Meaning |
|---|---|
| `g_objects`, `g_live_bytes` | Tracked objects and primary-record bytes (updated even without `objects=` or `disk=`). |
| `g_cap_over_objects`, `g_cap_over_bytes`, `c_cap_over`, `g_nuked_pending` | Temporary overshoot above `objects=` / `disk=` and removed objects awaiting final free. |
| `c_cap_nuke_objects`, `c_cap_nuke_disk`, `c_cap_nuke_stuck` | Capacity LRU removals for `objects=`, `disk=`, and last-resort stuck-reclamation removals. Vinyl's `MAIN.n_lru_nuked` counts these too. It also counts the rare removals for ESI data and for objects Hogan does not manage, which Vinyl's LRU still makes to free RAM. |
| `g_disk_bytes`, `g_disk_reserve`, `g_gc_cutoff` | Allocated database directory bytes, active reserve bytes, and active `gc_cutoff` × 1,000. |
| `c_disk_full`, `c_late_disk_full`, `c_too_big`, `c_late_too_big` | Saves refused for disk pressure or oversize limits (at creation vs at fetch completion). |
| `c_disk_compact`, `c_disk_compact_stopped`, `g_disk_compact_gap` | Forced flush/compaction requests and current backoff gap (seconds). |
| `g_unsaved_bytes`, `g_unsaved_peak` | Storage charged to finished unsaved objects, and its peak. Excludes their tag lists; dying bodies freed early remain charged until final destruction. Use `g_bytes` for current RAM-cap usage. |
| `c_unsaved_kept`, `c_unsaved_resumed`, `c_unsaved_transient`, `c_unsaved_dropped`, `c_unsaved_fail`, `c_unsaved_at_end` | Outcomes for objects created or finished while saves are paused, whose save was refused for a full queue, or whose batch copies fail. Every admission or transition counted in `c_disk_full`, `c_stop_unsaved` or `c_unsaved_at_end` ends in one of `c_unsaved_kept`, `c_unsaved_resumed`, `c_unsaved_transient` and `c_unsaved_dropped`. A resumed object whose batch copy fails starts another transition and kept outcome. |
| `c_unsaved_evict`, `c_unsaved_evict_dead` | Finished unsaved objects removed from the cache because a fetch or delivery reload needed their RAM, and purged or replaced unsaved objects whose bodies were freed early for the same reason. |

A background sampler reads RocksDB stats roughly once a second without blocking request threads:

| RocksDB gauge | Meaning |
|---|---|
| `g_rocksdb_memtable_bytes` | Current RAM used by all RocksDB memtables. |
| `g_rocksdb_cache_bytes`, `g_rocksdb_cache_pinned_bytes` | Current `blockcache=` usage and pinned bytes inside it. |
| `g_rocksdb_table_reader_bytes` | RAM used by open SST index and filter readers outside `blockcache=`. |
| `g_rocksdb_compactions`, `g_rocksdb_flushes`, `g_rocksdb_pending_bytes` | Running compactions, running flushes, and estimated pending compaction bytes. |
| `g_rocksdb_write_delayed`, `g_rocksdb_write_stopped` | `1` when RocksDB is slowing or stalling writes due to flush/compaction backlog. |

See [Object and disk limits](storage-limits.md).

## Tags and restoration

| Signal | Meaning |
|---|---|
| `c_tag_save`, `c_tag_reject`, `g_tag_reject_held` | Tagged objects saved, rejected at publication, and rejected non-Hogan objects still held for active requests. |
| `c_tag_purge_complete`, `c_tag_purge_fail`, `c_tag_purge_refused`, `g_tag_purge_jobs` | Completed, failed, refused, and currently queued/active tag purges. Any rise in fail/refused means the caller must retry. |
| `g_tag_uncertain` | `1` if this store is fenced by an ambiguous purge write error. This is a per-store signal, not whole-child health. |
| `g_tag_history_high`, `g_tag_history_entries` | Highest recorded purge generation and estimated distinct purged tags retained in `tag_gen`. |
| `g_tag_filter_bytes`, `c_tag_digests_checked`, `c_tag_filter_skip` | Fixed RAM filter size, tag digests checked, and checks resolved in RAM without touching RocksDB. |
| `c_tag_gen_lookup`, `c_tag_gen_match`, `c_tag_gen_read_fail` | Exact `tag_gen` lookups after a filter miss, lookups that found a newer purge, and failed `tag_gen` reads (fails closed). |
| `c_tag_stale_generation`, `c_tag_stale_read_fail`, `c_tag_stale_missing`, `c_tag_stale_bad_record`, `c_tag_stale_uncertain` | Breakdown of why `hogan.stale()` rejected an object. |
| `c_tag_stale_block_read`, `c_tag_stale_read_io` | RocksDB block reads and I/O calls triggered by tag freshness checks. |
| `g_tag_pending_bytes` | Live RAM used by the tag sets of objects waiting to be saved (excludes the fixed 32 KiB bucket directory). Tag sets of objects that will not be saved are counted in `g_bytes` instead. |
| `g_tag_registry_bytes`, `c_reaper_pass`, `c_reaper_killed`, `c_reaper_overflow` | Background reaper registry RAM, completed scan passes, stale objects killed, and overflow scans triggered when the pending dirty-tag table filled up. |
| `g_loaded`, `g_restore_scan`, `c_restored`, `c_restore_skip`, `c_restore_newest`, `c_restore_capped` | Restoration completion (`1` once startup finishes, including empty starts), whether the capacity scan ran (`0` = no caps, `1` = skipped via `hogan.closed`, `2`/`3`/`4` = ran), and per-object restore outcomes. |
| `g_unclean_wipe`, `g_wipe_files`, `g_unclean` | Whether this child started empty after an unclean stop, background files still being deleted, and whether this child's next restart will wipe. |
| `c_stop_unsaved`, `c_stop_fetch_fail` | Objects fetched after a stop warning that could not be saved or failed for want of room. |

Watch the tag-filter skip rate (`c_tag_filter_skip / c_tag_digests_checked`) together with the match rate (`c_tag_gen_match / c_tag_gen_lookup`). A falling skip rate with a low match rate means distinct purge churn is saturating the filter; raise `tag_filter=`.

Alert when `g_tag_uncertain=1`, retain failed invalidations, and remove traffic that depends on that store while storage is investigated. Query native fields with `vinylstat -n INSTANCE -1 -f 'HOGAN.*'`; use `vinyladm -n INSTANCE status` to establish whether the child is running. A missing field, failed collection, or stopped child is unknown or unhealthy, never a healthy zero.

With the pinned Vinyl tool, `vinylstat` can exit successfully and print retained `HOGAN.*` fields after the manager reports the child stopped, including its last uncertainty and unclean values. Check manager state as well as the fields: successful collection is not proof that a live child is healthy.

Ensure the existing collector includes the `HOGAN.<store>.*` namespace. A collector limited to `MAIN.*` or `MGT.*` misses this store-level fence. Do not wire uncertainty or `hogan.ready()` to a liveness-triggered restart: a fenced child is deliberately live, and a restart loop can repeatedly wipe it.

The uncertainty gauge remains set for the lifetime of a fenced child. If it clears without deliberate recovery, check the child identity, `MGT.child_start`, and `g_unclean_wipe`: a crash can cause Vinyl's ordinary supervision to replace the child and empty the store. `g_unclean=1` alone means that the next start will wipe; it does not mean the current store is fenced or unready. See [Recovering from a purge write error](disk-tags.md#recovering-from-a-purge-write-error).
