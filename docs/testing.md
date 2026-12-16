# Testing and fault injection

Run builds and tests through the [Docker harness](building.md). Test-only storage options require `HOGAN_DEBUG=1`; production builds reject them. The main suite skips fixtures that need these options when `HOGAN_DEBUG=0`.

## Test-only storage options

Use these only in disposable test stores. Paths must be absolute paths inside the container. Counts are plain decimal integers; time values have the units shown.

| Option | Default | Behaviour |
|---|---|---|
| `test_read_fail=<n>` | off | the *n*th RocksDB read of a reload, counted from 1, fails as if RocksDB had returned an error. |
| `test_tag_gen_gate=<path>` | off | hold the generation writer after it has published its conservative view but before the history write while the file exists. With `wal=1`, this also precedes the WAL sync. |
| `test_tag_gen_fail=<path>` | off | fail a generation batch before the RocksDB write, without publishing history. |
| `test_tag_gen_ambiguous=<path>` | off | while `<path>` exists, report an ambiguous outcome after RocksDB accepts the batch; while `<path>.before` exists, report the same error without committing. Both fence cached service. |
| `test_tag_save_fail=<path>` | off | while the file exists, fail tagged saves after their primary records and ID reservation enter the batch, exercising rollback. |
| `test_tag_read_fail=<n>` | off | fail the *n*th fixed tag-record read made by `hogan.stale()`. |
| `test_tag_record_corrupt=<path>` | off | while the file exists, make `hogan.stale()` reject its fixed tag record as malformed. |
| `test_tag_record_missing=<path>` | off | while the file exists, make `hogan.stale()` reject its fixed tag record as missing. |
| `test_write_fail=<path>` | off | while the file exists, every batch write fails as if RocksDB had returned an error. |
| `test_ban_fail=<path>` | off | while the file exists, the key of every new ban fails to be written, as if RocksDB had returned an error. Vinyl then exports its whole ban list. |
| `test_export_delay=<µs>` | off | sleep this long at the start of every ban list export, after Vinyl has taken its snapshot of the list. |
| `test_meta_delay=<µs>` | off | sleep this long in a TTL or ban event that changes the saved metadata, between its first check and the second one it makes before queueing. |
| `test_load_gate=<path>` | off | while the file exists, the loader waits before each saved object after the first. `<path>.held` is created when it starts waiting. An orderly stop releases this test wait. |
| `test_load_purge_gate=<path>` | off | while the file exists, the loader waits between checking an object against the remembered URL purges and inserting it. `<path>.held` is created when it starts waiting. An orderly stop releases this test wait. |
| `test_load_purge_max=<n>` | 65536 | how many purged URLs `hogan.purged()` remembers while a load is unfinished. |
| `test_save_gate=<path>` | off | while the file exists, the writer's copy of a new object waits between reading the object's ban and taking its metadata lock. `<path>.held` is created when a copy starts waiting. |
| `test_nofile=<n>` | off | set the open file limit to *n* (at least 64) instead of raising it. |
| `test_write_gate=<path>` | off | while the file exists, every batch write waits before it is made, so the queue fills. `<path>.held` is created when a write starts waiting. |
| `test_free_delay=<µs>` | off | sleep this long in every free of an object. Frees mostly run on Vinyl's expiry thread, so this holds it back. |
| `test_flush_fail=<path>` | off | while the file exists, every flush of a clean stop with `wal=0` fails as if RocksDB had returned an error, without flushing. |
| `test_late_free=<path>` | off | while the file exists, up to 16 frees of saved objects hold their deletes back until the end of the final close, after the marker has gone, and write them there as a free after the writer has stopped would. |
| `test_restore_unclean=1` | off | a start after a stop that was not clean restores the store instead of emptying it. Tests use it to check what reached disk before a crash or a failed stop. |
| `test_compact_idle=<s>` | 30 | how long no object must have been saved before deletes alone ask for a flush and compaction (see [space reclamation](storage-limits.md#freeing-space-after-deletes)). |

The parser in `src/hogan_storage.c` also exposes focused regression hooks: `test_tag_pending_buckets=1` forces hash collisions, `test_tag_pending_probe=/absolute/path` enables pending-lookup probe counters while that file exists, `test_esi_nuke=1` exercises ESI allocation fallback, and `test_unsaved=1M` overrides the unsaved-object keep budget. Use the corresponding fixtures in `tests/` for their setup.

## With the write-ahead log

Stores run without the write-ahead log unless they set `wal=1`. Set `HOGAN_WAL_SUITE=1` to build Hogan with `wal=1` as the default for every store that does not set `wal=`, and run the suite with it:

```sh
HOGAN_WAL_SUITE=1 scripts/docker-test.sh
HOGAN_WAL_SUITE=1 HOGAN_DEBUG=0 scripts/docker-test.sh
```

The build goes to `.work/hogan-wal`, with `-production` or `-asan` before `-wal` for those builds. A test that needs one mode names it and runs the same in both suites. The tests that set `wal=1` restore a store after `kill -9` with `test_restore_unclean=1` to check what the log brought back, fail a sync of the log, set `sync=1`, or, in `hogan_cap_disk_full.vtc`, count on the space preallocated for the log. `hogan_nowal_*.vtc` set `wal=0`.

## Other values of the tuning options

Set `HOGAN_EXPERIMENT_SUITE` to a comma-separated list of `wal_sync_once=`, `flush_threads=`, `small_memtable_div=`, `read_filter=` and the [experimental options](experiments.md#running-the-test-suite-with-other-values) to build Hogan with them as the starting point of every store and run the suite with it. The build goes to the output directory of the other settings with `-experiments` added.

## Walker tests

The normal tagged-store default is `walk=on`. Set `HOGAN_WALK_SUITE` to `off`, `count`, `kill` or `on` to override that default across the suite and exercise different cleanup modes:

```sh
HOGAN_WALK_SUITE=kill scripts/docker-test.sh
HOGAN_WALK_SUITE=on scripts/docker-test.sh
```

These are test builds, not deployment settings. Active walker modes use a minimum 100 ms gap instead of 60 seconds. History tables start with four slots instead of 1,024 so tests exercise resizing; a store’s explicit `test_tag_history_min=` overrides this. Each rebuild logs `hogan: walk suite: history rebuilt` to stderr.

Outputs are isolated under `.work/hogan-walk-off`, `.work/hogan-walk-suite` for `count`, `.work/hogan-walk-kill` and `.work/hogan-walk-on`. Production or ASan builds insert `-production` or `-asan` before `-walk`, for example `.work/hogan-production-walk-kill`.

After the main debug suite has prepared Vinyl, run the dedicated checks:

```sh
scripts/docker-test-walker-mutants.sh
scripts/docker-test-walker-model.sh
```

The mutation script introduces deliberate retirement-rule faults and requires the named tests to reject them. It defaults to the `gate` set, three test processes, and an additional body check with counter assertions disabled. Its report calls a failure a body assertion only when the failure is a response-body check; a timeout or progress wait is reported separately. Mutant builds stay under `.work/walker-gate/build`; reports go to `.work/walker-gate/mutants`.

The model script defaults to seeds `1-20`, three processes, `walk=on` and normal killing. It writes under `.work/walker-gate/model`. For a selected range or mode:

```sh
HOGAN_MODEL_SEEDS=1-100 HOGAN_MODEL_WALK=kill scripts/docker-test-walker-model.sh
```

Set `HOGAN_MODEL_TRIM=1` to run the same independent body and object-ID oracle with an eight-entry history. Each seed first caches an untagged witness, fills and trims its own history, and requires that witness to reload above the recorded floor. A second trim follows the clean restart. The oracle rejects any later response whose object ID is below an acknowledged floor, including through kill-9.

The model triggers passes manually, so it does not establish automatic scheduling. Separate fixtures cover unresolved floor-stale objects (`hogan_walk_floor_unresolved.vtc`), held-entry overflow (`hogan_walk_held_overflow.vtc`), failed delayed retries (`hogan_walk_retry_failure.vtc`) and wait accounting (`hogan_walk_wait_gap.vtc`). Each requires progress without a new purge to trigger it.

The model can also run mutant builds through `HOGAN_MODEL_BUILDS`. Both scripts rebuild missing outputs or those made from different source. Their headers list the full controls for repetitions, output paths and selected mutants.

## History and walker fault switches

All switches below require a debug build. The defaults describe ordinary builds; walker-suite builds use the shorter interval and smaller history table above.

| Option | Default | Behaviour |
|---|---|---|
| `test_tag_history_min=<slots>` | `1024` | Start the history table with 4–1,024 slots to exercise growth and shrinkage with fewer purges. |
| `test_tag_trim=<count>` | Disabled | Trim to the history limit minus this many entries instead of the normal 4,096 or quarter-limit allowance. The allowance is capped at the limit minus one. |
| `test_tag_trim_gate=<path>` | Disabled | Hold the purger after trim selection with only the history-change lock held; `<path>.held` signals the wait. The trim-lock regression checks walker contention through `c_test_change_wait`. |
| `test_walk_now=<path>` | Disabled | Disable timed passes. When the file appears, remove it, run one pass and create `<path>.done` after publishing counters. Requires an active walker. |
| `test_walk_gate=<dir>` | Disabled | Pause at named points while `<dir>/<point>` exists and create `<point>.held`. Shutdown releases waits. See the pause points below. |
| `test_walk_set_max=<count>` | `65536` | Limit tags tracked as still carried in one pass; range 1–65,536. Exceeding it prevents history retirement. |
| `test_walk_interval=<milliseconds>` | `60000` | Minimum pass gap; range 1–3,600,000. |
| `test_walk_nokill=1` | Disabled | Look up stale IDs without killing or pausing. Requires `walk=kill` or `walk=on`. |
| `test_walk_record_corrupt=<path>` | Disabled | While the file exists, make tag-record decoding fail so a pass cannot retire history. |
| `test_walk_iter_fail=<count>` | Disabled | Fail a scan after this many records, simulating a RocksDB read error. |
| `test_walk_queued_max=<count>` | `4096` | Maximum stale pending-save objects removed per pass; range 1–4,096. Excess work counts in `c_walk_queued_left`. |
| `test_walk_held_max=<count>` | `65536` | Maximum purge-history entries held for running fetches; range 1–65,536. Excess entries require a later full pass. |
| `test_walk_backlog=<count>` | `4096` | Pause removals above this writer-queue or expiry-inbox length; range 1–4,096. Requires `walk=kill` or `walk=on`. |
| `test_walk_kill_id=<path>` | Disabled | Also try to kill up to sixteen decimal object IDs listed one per line. Requires `walk=kill` or `walk=on`. |
| `test_walk_wait=<milliseconds>` | `30000` | Total pause and fence-wait allowance; range 1–30,000. Requires an active walker. |
| `test_walk_sync_fail=<path>` | Disabled | While the file exists, fail the pre-retirement WAL sync without performing it. Requires `walk=on`; the fault takes effect only with `wal=1`. |
| `test_walk_retire_fail=<path>` | Disabled | While the file exists, fail the history-removal write without performing it. Requires `walk=on`. |
| `test_stale_gate=<path>` | Disabled | Hold `stale()` after taking an object reference but before reading history; `<path>.held` signals the wait. |
| `test_free_gate=<path>` | Disabled | Hold final free after queueing record deletion but before releasing pending tags; `<path>.held` signals the wait. |
| `test_write_step=<path>` | Disabled | While `<path>.on` exists, let one batch through each time `<path>` appears, removing that file. `<path>.held` signals a wait; shutdown releases it. |
| `test_insert_gate=<path>` | Disabled | Hold expiry insertion after publication but before the walker can find the object; `<path>.held` signals the wait. |
| `test_publish_gate=<path>` | Disabled | Hold a fetch inside `OEV_INSERT`, after Vinyl has made the object visible and before this tagged store judges an object it did not store with a stub; `<path>.held` signals the wait. |
| `test_fetch_end_gate=<path>` | Disabled | Hold a fetch that called `begin_fetch()` for this store at the end of its task, after Vinyl has finished the object and killed the one it replaces, while the fetch still holds its reservation; `<path>.held` signals the wait. |

Walker pause points are `snapshot` (still holding the startup ordering lock), `started` (after releasing it), `kill` (before each removal), `kill.<n>` (before removal number *n*, starting at one), and `scanned`. In `walk=on`, additional points are `synced`, `written` and `retired`. `written` holds history-change and ordering locks between the removal write and its application in RAM, so concurrent purges wait. Gates require `walk=count`, `walk=kill` or `walk=on`.

## WAL synchronisation errors

The dedicated fault mode builds a preload library inside Docker and runs selected fixtures sequentially:

```sh
HOGAN_DEBUG=0 HOGAN_WAL_FAULTS=1 scripts/docker-test.sh
HOGAN_DEBUG=1 HOGAN_WAL_FAULTS=1 scripts/docker-test.sh
HOGAN_DEBUG=1 HOGAN_ASAN=1 HOGAN_WAL_FAULTS=1 scripts/docker-test.sh
```

The helper returns one `EIO` from `fsync` or `fdatasync` only for a WAL descriptor in the fixture’s database directory. Each fixture requires evidence that the fault fired. Production tests cover purge failure, a request held for delivery, restart quarantine and replay. The suite also exercises a real WAL-sync error at the walker’s pre-retirement fence. Debug and ASan tests also fail the loader’s final deletion batch and check that it does not report successful deletion. The fixtures set `wal=1`. Ordinary suites explicitly skip these fixtures. These tests exercise write errors; they do not prove hardware power-loss durability.

## Campaign disk guard

For a detached Docker campaign on a Linux benchmark server, run `bash scripts/guard-campaign-disk.sh EVIDENCE_DIR LAUNCHER_PID CONTAINER_NAME` alongside its launcher. The server must permit noninteractive `sudo` for `du` and Docker. The evidence directory must already exist. The guard samples that directory and its filesystem every 20 seconds, stopping the supplied launcher and container if evidence exceeds 10 GiB or free space falls below 50 GiB. Override these defaults with `DIRECT_REPRO_EVIDENCE_MAX_BYTES`, `DIRECT_REPRO_MIN_FREE_KIB` and `DIRECT_REPRO_GUARD_INTERVAL_SECONDS`.

Passing tests can delete files while `du` visits them. The guard accepts the remaining numeric total even when that scan returns nonzero, and records its exit status. If either measurement is unavailable, it records `DISK_GUARD_ERROR` and stops the campaign. It writes samples to `disk-guard.log`, scan diagnostics to `guard-scan.stderr`, and stop reasons to `status`. This monitor supplements the launcher's hard timeout; it does not replace it.

Run `python3 -I tests/campaign_disk_guard_test.py` inside the prepared Docker build environment to check partial scans, missing measurements and both disk limits. The tests substitute disk and Docker commands and signal only their own dummy launcher processes.
