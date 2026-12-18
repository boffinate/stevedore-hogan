# Testing and fault injection

Run builds and tests through the [Docker harness](building.md). Test-only storage options require `HOGAN_DEBUG=1`; production builds reject them. The main suite skips fixtures that need these options when `HOGAN_DEBUG=0`.

Tests check behaviour. To measure performance, memory or restart time, use the [benchmark harness](../benchmark/README.md).

## Test-only storage options

Use these only in disposable test stores. Paths must be absolute paths inside the container. Counts are plain decimal integers; time values have the units shown.

| Option | Default | Behaviour |
|---|---|---|
| `test_read_fail=<n>` | off | the *n*th RocksDB read of a reload, counted from 1, fails as if RocksDB had returned an error. |
| `test_tag_gen_gate=<path>` | off | hold the generation writer after it has published its conservative view but before the history write while the file exists. |
| `test_tag_gen_fail=<path>` | off | fail a generation batch before the RocksDB write, without publishing history. |
| `test_tag_gen_read_fail=<path>` | off | while the file exists, fail exact `cf_tag_gen` point lookups as if RocksDB returned an error (fails closed with `c_tag_gen_read_fail`). |
| `test_tag_lookup_gate=<path>` | off | hold unlocked tag-generation checks after the filter/RocksDB loop and before the closing commit-ring validation; `<path>.held` signals the wait. |
| `test_tag_gen_ambiguous=<path>` | off | while `<path>` exists, report an ambiguous outcome after RocksDB accepts the batch; while `<path>.before` exists, report the same error without committing. Both fence cached service and exit the child for manager replacement. |
| `test_tag_no_restart=1` | off | keep the child alive after the ambiguous-write fence so tests can inspect held deliveries and publication. This suppresses the normal child exit and is rejected by production builds. |
| `test_tag_save_fail=<path>` | off | while the file exists, fail tagged saves after their primary records and ID reservation enter the batch, exercising rollback. |
| `test_tag_read_fail=<n>` | off | fail the *n*th fixed tag-record read made by `hogan.stale()`. |
| `test_tag_record_corrupt=<path>` | off | while the file exists, make `hogan.stale()` reject its fixed tag record as malformed. |
| `test_tag_record_missing=<path>` | off | while the file exists, make `hogan.stale()` reject its fixed tag record as missing. |
| `test_write_fail=<path>` | off | while the file exists, every batch write fails as if RocksDB had returned an error. |
| `test_ban_fail=<path>` | off | while the file exists, the key of every new ban fails to be written, as if RocksDB had returned an error. Vinyl then exports its whole ban list. |
| `test_export_delay=<µs>` | off | sleep this long at the start of every ban list export, after Vinyl has taken its snapshot of the list. |
| `test_meta_delay=<µs>` | off | sleep this long in a TTL or ban event that changes the saved metadata, between its first check and the second one it makes before queueing. |
| `test_load_gate=<path>` | off | while the file exists, the loader waits before each saved object after the first. `<path>.held` is created when it starts waiting. The child does not answer the manager meanwhile, so vtest's `vinyl -start` does not return; a test acts from a script started in the background before it. Held past the manager's limit, the start is killed. |
| `test_save_gate=<path>` | off | while the file exists, the writer's copy of a new object waits between reading the object's ban and taking its metadata lock. `<path>.held` is created when a copy starts waiting. |
| `test_nofile=<n>` | off | set the open file limit to *n* (at least 64) instead of raising it. |
| `test_write_gate=<path>` | off | while the file exists, every batch write waits before it is made, so the queue fills. `<path>.held` is created when a write starts waiting. |
| `test_free_delay=<µs>` | off | sleep this long in every free of an object. Frees mostly run on Vinyl's expiry thread, so this holds it back. |
| `test_flush_fail=<path>` | off | while the file exists, every flush of a clean stop fails as if RocksDB had returned an error, without flushing. |
| `test_late_free=<path>` | off | while the file exists, up to 16 frees of saved objects hold their deletes back until the end of the final close, after the marker has gone, and write them there as a free after the writer has stopped would. |
| `test_restore_unclean=1` | off | a start after a stop that was not clean restores the store instead of emptying it. Tests use it to check what reached disk before a crash or a failed stop. |
| `test_compact_idle=<s>` | 30 | how long no object must have been saved before deletes alone ask for a flush and compaction (see [space reclamation](storage-limits.md#freeing-space-after-deletes)). |

The parser in `src/hogan_storage.c` also exposes focused regression hooks: `test_tag_pending_buckets=1` forces hash collisions, `test_tag_pending_probe=/absolute/path` enables pending-lookup probe counters while that file exists, `test_esi_nuke=1` exercises ESI allocation fallback, and `test_unsaved=1M` overrides the unsaved-object keep budget. Use the corresponding fixtures in `tests/` for their setup.

## Other values of the tuning options

Set `HOGAN_EXPERIMENT_SUITE` to a comma-separated list of `flush_threads=`, `small_memtable_div=`, `read_filter=` and the [experimental options](experiments.md#running-the-test-suite-with-other-values) to build Hogan with them as the starting point of every store and run the suite with it. The build goes to the output directory of the other settings with `-experiments` added.

## History fault switches

All switches below require a debug build.

| Option | Default | Behaviour |
|---|---|---|
| `test_stale_gate=<path>` | Disabled | Hold `stale()` after taking an object reference but before reading history; `<path>.held` signals the wait. |
| `test_publish_gate=<path>` | Disabled | Hold a fetch inside `OEV_INSERT`, after Vinyl has made the object visible and before this tagged store judges an object it did not store with a stub; `<path>.held` signals the wait. |
| `test_fetch_end_gate=<path>` | Disabled | Hold a fetch that called `begin_fetch()` for this store at the end of its task, after Vinyl has finished the object and killed the one it replaces, while the fetch still holds its reservation; `<path>.held` signals the wait. |

## Campaign disk guard

For a detached Docker campaign on a Linux benchmark server, run `bash scripts/guard-campaign-disk.sh EVIDENCE_DIR LAUNCHER_PID CONTAINER_NAME` alongside its launcher. The server must permit noninteractive `sudo` for `du` and Docker. The evidence directory must already exist. The guard samples that directory and its filesystem every 20 seconds, stopping the supplied launcher and container if evidence exceeds 10 GiB or free space falls below 50 GiB. Override these defaults with `DIRECT_REPRO_EVIDENCE_MAX_BYTES`, `DIRECT_REPRO_MIN_FREE_KIB` and `DIRECT_REPRO_GUARD_INTERVAL_SECONDS`.

Passing tests can delete files while `du` visits them. The guard accepts the remaining numeric total even when that scan returns nonzero, and records its exit status. If either measurement is unavailable, it records `DISK_GUARD_ERROR` and stops the campaign. It writes samples to `disk-guard.log`, scan diagnostics to `guard-scan.stderr`, and stop reasons to `status`. This monitor supplements the launcher's hard timeout; it does not replace it.

Run `python3 -I tests/campaign_disk_guard_test.py` inside the prepared Docker build environment to check partial scans, missing measurements and both disk limits. The tests substitute disk and Docker commands and signal only their own dummy launcher processes.
