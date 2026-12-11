# Disk tags

Disk tags are experimental and disabled by default. Candidate logical, pacing, RAM and save-queue checks passed at 1M, 3M and 10M objects. Large broad purges overflowed the cleanup ring and full index reclamation was not established within the observed window; the historical 3M control also failed cleanup drainage. Comparative acceptance and the VMOD-attributed latency gate remain open.

Disk tags use the Hogan extension and its matching VMOD, built against the patched Vinyl revision pinned by `scripts/docker-test.sh`. Load the extension with `-E`, enable a stored response header with `tags=`, and import the VMOD from the same build output directory. The harness applies the Vinyl publication-event, waiting-list and named publication-rejection-flag patches; an unpatched Vinyl build does not provide this contract.

```
vinyld -E /opt/hogan/libhogan.so \
    -s hogan=hogan,/var/lib/hogan,2G,tags=X-Cache-Tags
```

```vcl
import hogan from "/opt/hogan/libvmod_hogan.so";

sub vcl_backend_fetch {
    hogan.begin_fetch("hogan");
}

sub vcl_hit {
    if (hogan.stale()) { return (restart); }
}

sub vcl_deliver {
    if (hogan.stale()) { return (restart); }
}

sub vcl_backend_refresh {
    if (hogan.stale()) { return (retry); }
}

sub vcl_recv {
    if (req.method == "PURGE") {
        if (!hogan.invalidate("hogan", req.http.X-Purge-Tag)) {
            return (synth(503, "Tag purge did not complete"));
        }
        return (synth(200, "Tag purge complete"));
    }
}
```

Restrict purge requests to trusted callers in your deployment VCL. The store argument is its `-s` identifier. There is no cross-store operation or soft-purge API. `hogan.stale()` is required at the start of both `vcl_hit` and `vcl_deliver`; restart when it returns true. It identifies the store from the selected object, so it takes no store argument. The call in `vcl_deliver` also catches an object whose read from disk failed, which would otherwise be delivered as a 503, and reads back a body that is still on disk before any header is sent, so that a failed read restarts instead of cutting the response short: the restart fetches it from the backend again. If `vcl_deliver` changes `resp.status`, `ETag` or `Last-Modified`, call it after those changes, because it skips the read for a response that will be a 304. In `vcl_backend_refresh` it checks only that the stale body of a 304 can be read, and the retry then fetches the whole object; it does not take part in the tag checks. VCL without these calls gets one truncated response (or, for a conditional fetch without streaming, one 503, and for an ESI include, a page without that include) per body that cannot be read, and the next request fetches the object again. The [eviction section of the README](../README.md#eviction) has the details.

Enabling tagging on an existing database, or changing the configured tag header, clears its cached objects before restoration. Hogan persists the configuration with that reset and preserves its ID high-water mark. This avoids serving old header-tagged objects whose tags were never recorded under the new configuration. Disabling tags records the disabled state; enabling them again also resets the cache.

The configured response header contains comma-separated, case-sensitive ASCII HTTP tokens, for example `X-Cache-Tags: product-123, catalogue`. Whitespace around tokens is allowed. Empty tokens, repeated header fields, embedded zero bytes and invalid token characters reject reusable tagged publication. `foo`, `Foo` and `foobar` are different tags. The current limits are 512 tokens and 16 KiB per header, 16 MiB of pending membership allocations per store, 4,096 active captured backend tasks and sixteen waiting or running purge jobs per store. Bounds include pending descriptors and tag bytes; allocator bookkeeping costs additional memory.

Pending memberships use a fixed directory of 4,096 bucket heads, allocated only for stores with tags enabled. Its baseline cost is 32 KiB on 64-bit builds, separate from the 16 MiB live-membership limit and from `g_tag_pending_bytes`. That gauge counts the actual node and allocated tag-set footprint and returns to zero after pending saves drain. The directory does not resize. IDs pass through the existing 64-bit mixer and still compare by their full value: expected chain work follows the pending population divided by 4,096, while a worst-case collision chain remains linear. Only uncommitted memberships retain decoded tags; committed resident objects and stubs do not acquire a persistent RAM tag cache. The directory is RAM overhead and does not alter the physical disk reserve.

`begin_fetch()` reserves a unique object ID before origin access. Repeat calls within a backend task preserve that reservation. Task finalization removes its busyobj association before freeing the state; a retry after task rollback reserves again. Object IDs and purge generations come from the same allocator. A purge of an unrelated tag leaves the fetch reusable; a purge of one of its tags after reservation rejects publication. Tagged publication without a matching reservation fails closed. Private responses are excluded.

Tagged responses allocated in Transient, including short-lived responses and allocation fallbacks, are unavailable for reuse. The storage-neutral publication event rejects them before visibility; insertion removes their newly acquired expiry reference. For a 304 refresh, the copied body's source is checked against its own ID and original tags, even if the replacement changes or drops them. The replacement must also pass its own reservation check. A source rejected during 304 publication sets Vinyl’s named `OF_PUBLISH_REJECTED` object flag through `ObjSetFlag`; `hogan.stale()` checks that explicit reason before dispatching by storage. It therefore refuses a held copied response even when VCL moved it to malloc, Transient or another Hogan store. Ordinary objects in those stores without a Hogan stub still return false.

## Completion and recovery

`invalidate()` queues one digest in a bounded generation writer and waits. The writer groups waiting jobs, reserves generations, and writes the tag generations, history floor changes and allocator high-water mark together in a RocksDB batch with WAL synchronization, regardless of `sync=`. Only after success does it publish the new history view and acknowledge the purges. It neither walks objects nor waits for ordinary queued saves. It returns false on invalid arguments, exhausted IDs, admission refusal or write failure. A real RocksDB write error can have an ambiguous outcome; this process then refuses further purges until reopening reconciles its durable history. The debug pre-write failure hook has a known outcome and permits retry. History loads before reads, fetch reservations or purges are admitted, so purges can succeed during object restoration.

The writer holds the publication barrier through WAL synchronization, so fetch reservations and publication checks cannot overtake a purge. Hit checks use a separate mutex for the published RAM view. They can complete against the previous view while a purge is syncing; the writer installs the entire new view before acknowledgement. Fixed-record I/O runs outside the view mutex, then the check validates against the current view again.

At the final `hogan.stale()` call, any matching purge acknowledged before that decision makes an older object stale. A response already being transmitted can finish. Both VCL checks are needed: an object selected before a purge may still be waiting to deliver after acknowledgement. A stale check kills the old object and asks VCL to restart; repeated metadata failures can exhaust the restart limit and produce a synthetic 503.

`hogan.object_id()` exposes the current Hogan object's immutable allocation ID in `vcl_hit` and `vcl_deliver`. An external verifier can capture it with the response version and tags to detect missing saves or replacements that disappeared from the store. The decimal ID is assigned when Hogan reserves an object before origin access. It is not proof of a durable save and must not be treated as a persistence acknowledgement.

The hit check compares the history floor before all shortcuts, including the known-untagged shortcut. An object newer than every published purge needs no tag read. Otherwise, tagged objects take their packed tags from the pending save while it has not committed, including saves that failed and left a live RAM object. Committed objects read the packed record from `fixed` through RocksDB, outside the purge lock, then compare against one consistent history view. No decoded tag list stays with resident objects or stubs. A request may reuse its hit verdict at deliver only for the same live object ID with an unchanged purge counter and floor. Missing, malformed or unreadable records fail closed.

A bounded RAM table stores only purged digests and their latest generation. Its default usable capacity follows `objects=`; with no object cap, it uses 1,048,576 entries. `tag_history=<n>` selects a separate capacity, including deliberately small floor tests. Re-purging an existing tag overwrites its entry. When a purge finds the history full, it trims it to its limit less 4,096 entries, or less a quarter of a limit under 16,384, so the history stays within that many entries of its limit. It drops the oldest entries, and the dropped generations raise a durable floor in the same write that removes those entries. A tag the purge purges again keeps its entry, with the new generation, even if its old one was among the oldest; only a history smaller than the purge's batch can drop entries of the batch's own. Every older object is then stale, including unrelated and untagged content. Entries are never discarded merely because they are old.

The table is sized for what it holds. It starts at 1,024 slots of 24 bytes (24 KiB) and, before a purge would fill more than three quarters of it, is rebuilt at twice the size, up to the largest size, which holds the limit at three quarters full: 1,398,102 slots, 33.6 MB, at the default limit. With `walk=on` the walker rebuilds it smaller at the end of its look once it is less than an eighth full, to the smallest size at most a quarter full; a table has to triple its entries to grow again and lose half to shrink again, so it does not go back and forth at a boundary. A restart loads the history into a table grown as it loads, at the size the history needs. The new table is filled while hit checks go on reading the old one: every change to the history is made holding the lock that orders IDs and purges, and the lock that hit checks take is held only to swap the two. A third lock, taken before that one, is held by whoever changes the history throughout: by the purge writer for a whole purge, and by the walker for each of its holds. So a trim chooses the entries it drops in one pass over the table while fetches go on, before it takes the lock that orders IDs and purges, and holds that lock only to draw the new generations, add the batch's own entries to the choice and write. The longest copy is the step to the largest size; in `tests/hogan_generations_test.c` on an arm64 Docker VM it took 20 to 22 ms at the default limit and 147 to 153 ms with `objects=3600000`, which a purge or a fetch start can wait for, and the swap under a microsecond. A purge whose growth cannot be allocated is refused before anything is written, as is one whose trim list cannot be allocated, and the next purge tries again; a smaller table that cannot be allocated is left for the next look. `g_tag_history_bytes` is what the table has allocated now, `g_tag_history_peak_bytes` includes both tables during a copy, and `c_tag_history_rebuild` counts rebuilds while running.

At open, Hogan validates history and raises its allocator above the saved ID mark, every object key, the purge high-water mark and the floor before setting the restoration boundary. Corrupt history prevents open. The loader deletes stale primary records without reading bodies and reconstructs the tagged flag from validated packed metadata. Format and tag-header resets retain history and allocator ordering.

A store with `tags=` runs `walk=kill` unless `walk=` says otherwise: a background walker removes purged objects. After a purge, and no sooner than 60 seconds after its last pass, it reads the saved tag records and the tag sets still waiting to be saved, and kills each object it finds purged. The object's RAM, its records on disk and its place under `objects=` and `disk=` are given back once no client is reading it. With `walk=kill` the walker does not change the purge history, and does not look at it beyond the hold that starts each pass; only `walk=count` and `walk=on` look at every entry, in short holds of the lock that orders IDs and purges, and count the entries no object needs. Physical disk space returns after compaction. With `walk=off` there is no walker, and purged objects remain counted against `objects=` and `disk=` until a stale hit, expiry or cap eviction removes them.

With `walk=on`, the walker also retires history entries: it removes from `tag_gen` and from the RAM table the entries that no object needs any more, so the table fills, and is trimmed, less often. A pass retires the entry of a tag only if the purge came before the pass began; the pass read every saved tag record through one snapshot and every tag set waiting to be saved, and found none that carries the tag with an ID below the purge's generation; no fetch that drew its ID before the purge is still running; and the entry is not the newest, whose generation start-up checks against the saved high-water mark. The snapshot and the look at the waiting tag sets are taken in one hold of the lock that orders IDs and purges, so an object written in between is in one place or the other. An object freed before the pass began may be in neither place while its delete still waits in the writer's queue, so before it removes anything the pass queues a fence record behind that delete, waits until the writer has written it, and syncs the write-ahead log. The removal itself is not synced: if a crash loses it, the entry comes back, which is safe. A pass that cannot look at everything (a record it cannot decode, a scan error, more tags carried than it can track), or that is stopped by the store closing, a failing or stopped writer, an uncertain history, a failed sync or 30 seconds of waiting, removes nothing further; a failed removal write leaves the entries in RAM and stops the pass. An entry held back only by a running fetch is tried again once a second, with every check made again on the current history, until it goes or the next pass begins. The look at the history is made in short holds of that lock, each removing at most 512 entries in one write; after a hold that another thread waited for, the walker pauses three times as long as the hold, because a mutex let go and taken again at once is nearly always won back by the same thread. A purge that grows the RAM table between two holds moves every entry, so the look then begins again from the start; only purges grow the table and only the walker shrinks it, so this happens a bounded number of times. Removing entries moves those behind them in the table, so an entry can land in a slot the look has already passed; it is kept, and a pass that retired anything is followed by one more after the usual gap, with or without a purge, which judges it. The gap to the next pass is twenty times the last pass's length less what its look spent waiting for that lock or giving way. While the history is more than half full the gap is one second at most, so that retirement makes room before the history reaches its limit, but only while passes are making room: the first pass after the history passes half full comes within a second, and a later one only if the pass before it, with its retries, retired an entry. A pass that retires nothing, because objects still carry the tags or fetches hold the entries back, shows that hurrying would only rescan the store every second; `walk=kill` and `walk=count` retire nothing and never hurry.

Process-kill tests establish recovery ordering. They do not establish hardware power-loss durability; that needs storage fault testing.

## Storage and resource accounting

Format 5 stores purge generations in the `tag_gen` column family. The `fixed` record has a versioned packed suffix containing sorted, distinct 128-bit tag digests, or an explicit untagged encoding, so an object's tags are written in the same batch as its `meta`, `fixed` and `body` records. Hogan keeps no index from tags to objects: a purge records a generation, and the hit check, the 304 check and the loader compare each object's packed digests against the history. The fixed record's reserved flag byte records whether the object has tags. Existing incompatible object formats are cleared according to Hogan's format-reset policy; IDs retain their durable high-water mark.

The permanent stub is 48 bytes; its resident pointer lives in the 80-byte allocation wrapper. The shared-Vary dictionary keeps at most 4,096 exact encoded strings and 1 MiB including its table allocations; saturation falls back to inline bytes. Disk records retain raw Vary encodings. Dictionary entries remain valid for process lifetime, including late object destruction after storage close. `scripts/docker-layout.sh` verifies the allocator classes in the Docker build: 48→48, 56→64, 72→80 and 80→80 requested→allocated bytes. These are structure and allocator measurements, not total service RAM measurements.

The RAM size continues to cover resident bodies and headers. The pointer-only registry, pending tags, the `tag_gen` memtables and RocksDB compaction output add costs outside that size. The physical disk reserve adds `tag_gen` memtable and pending-publication room; directory scans include all database files, and forced flushes include `tag_gen`. The logical live-byte target still describes primary records. Existing untagged disk-cap measurements do not establish tagged churn capacity. The registry grows by shard at 75% occupancy and releases an empty shard's pointer array; partially populated shards retain capacity. `g_tag_registry_bytes`, `g_tag_pending_bytes`, `g_tag_purge_jobs` and the tag save and purge counters expose these costs and work.

## Validation and measurements

Run all builds in the documented Docker environment, with separate debug, production and ASan outputs:

```
scripts/docker-test.sh
HOGAN_DEBUG=0 scripts/docker-test.sh
HOGAN_ASAN=1 scripts/docker-test.sh
scripts/docker-test-tags.sh
scripts/docker-test-generations.sh
HOGAN_GEN_ASAN=1 scripts/docker-test-generations.sh
scripts/docker-test-generation-mutants.sh
scripts/docker-vary-test.sh
```

After `scripts/docker-test.sh` has built the non-ASan Vinyl output, run `scripts/docker-layout.sh` to verify allocator classes against that build.

The standalone tag test exercises header parsing: token validation, duplicate compaction and the input bounds. The mixed workload accepts a built-in tag mode:

```
scripts/docker-mixed-load.sh 256M 100000 30 5 hogan
```

It reports request latency, completed purge rate, purge completion percentiles and scheduling delay. Run identical baselines and repeat at 20, 100 and 500 requested purges per second before drawing capacity conclusions. A growing scheduling delay means the synchronous driver cannot sustain its requested rate. Resource and latency budgets, directory-based ID resolution, hardware power-loss fault testing and full production workload measurements remain acceptance work; this prototype does not establish those results.

## Generation validation

Astra approved the first-step code after reviewing history durability, ID exhaustion, queued saves, record validation and 304 publication across storage destinations. Docker validation passed the 121-test debug and ASan suites, plus the deterministic generation-lock test in both builds (122 distinct tests); ASan reported no errors. The production suite passed its 87 eligible tests. The tag-index and generation unit tests passed, including ASan/UBSan for generations.

The mutation harness covers nine deliberate faults: removed publication checks, loading no history, reusing IDs after an empty-store purge, missing restored tagged flags, ignoring queued tags, acknowledging an injected failed history write, releasing the publication mutex before sync, routing hit readers through that mutex, and restoring a linear pending-membership lookup. Baseline VTCs must pass before any mutation counts; build failures and timeouts alone do not count as caught faults. The lock test uses a second thread’s try-lock at the gated write, independently of the write-failure check.

The hit-cost follow-up passed the 88-test production suite, all 49 selected tag/SST tests, and 20 repeated busy-waiter/304 ordering tests. Nine distinct targeted ASan tests passed across runs without ASan reports. An earlier ASan attempt was interrupted while its test supervisor waited after the requests finished; the corrected socket-watchdog fixtures passed. The new resident/stub tests fail against the original reader barrier and its deliberate mutation. SST tests create actual fixed-family SSTs and reopen through binary, fixed-only and global two-level layouts.

A remote 1M-object steady-churn decision round compared five controls with three selected observations at the same configured 437 MiB resident budget, 16 MiB memtable and shared 16 MiB block cache. With the reader lock split and `sst_index=fixed`, median service CPU fell from 439.08 to 187.13 seconds per million measured completed hits, hit p99 from 8.988 to 0.526 ms, and service read bytes from 154.82 to 7.86 GB per two-minute interval. Both later independent pairs confirmed the improvements; tag-purge p99 remained about 10.17 ms. One selected observation also contributed to setting selection. Actual RSS was measured separately, so these are equal-configured-budget results. The workspace report is `investigations/20261208-hogan-hit-optimizations/findings.md`.

A later candidate fixed pending-membership lookup backpressure and passed the declared 1M, 3M and 10M logical, pacing, RAM and save-queue gates. Large 100% broad purges overflowed the cleanup ring; those cells did not require index reclamation to converge. The parent campaign failed when historical control 3M-B4 missed its cleanup drain deadline, so the 3M comparative verdict remains unavailable. The separate candidate continuation and the earlier failed 100% broad-purge attempt are documented in `docs/generational-tags-acceptance.md`; all 848 transferred remote artifacts passed SHA-256 verification and the final independent audit is complete.

The [generation benchmark protocol](generational-tags-benchmark.md) records the broader measurement scope. Physical power-loss testing, active cap-eviction pressure and the walker (`walk=`) remain outside the completed candidate checks. `sst_index=fixed` is opt-in; binary indexes remain the default.

## Measurements of the preceding purge-walk implementation

The observations below predate generations and do not measure this implementation. Run a fresh control cohort before comparing latency or memory.

Docker validation passed 90 debug tests, 65 production tests and 90 ASan tests, with no ASan reports. Each debug and ASan run includes the 89-test suite plus a separate writer-outage regression that checks failed invalidation, a successful retry after recovery and an immediate process kill. Other coverage includes exact tags, pending saves, a fetch crossing purge completion, a later busy waiter, 304 dependency reuse, tagged Transient fallbacks (including Hogan-backed Transient), two-store isolation, body eviction, restart, acknowledged-purge process kill, loader readiness, enabling tags on an existing database, lazy cleanup and ID-reservation rollback after a failed tag save. The standalone Vary dictionary also passed debug, production and address/undefined-behavior sanitizer runs.

A standalone one-million-membership index run took 3.34 s and peaked at 123,668 KiB RSS. Its reverse-index SST held 6,797,221 bytes and its forward-index SST 9,858,187 bytes. The `HOGAN_TAG_MILLION` switch that reproduced it was removed with the index, so it can no longer be rerun. This measurement includes index construction and enumeration, and is distinct from the HTTP purge result.

The following short production runs used the same aarch64 OrbStack Docker environment, 32 MiB resident budget, 1,000 prefilled objects, 4 KiB bodies, twelve reader threads, two insertion threads and five seconds of mixed load. Every request returned the expected bytes. Each purge used tag `site`, shared by every object, and synchronized the WAL:

- Requested 5/s: completed 4.98/s; purge p50 25.40 ms, p95 33.98 ms, p99/max 35.89 ms; maximum scheduling delay 4.80 ms.
- Requested 20/s: completed 19.89/s; purge p50 17.14 ms, p95 28.66 ms, p99 31.34 ms, max 32.41 ms; maximum scheduling delay 5.75 ms.
- Requested 100/s: completed 70.49/s; purge p50 13.43 ms, p95 22.09 ms, p99 26.61 ms, max 68.06 ms; maximum scheduling delay 1,468.76 ms.
- Requested 500/s: completed 72.09/s; purge p50 13.00 ms, p95 22.33 ms, p99 30.31 ms, max 66.03 ms; maximum scheduling delay 4,260.14 ms.

The last two runs saturated this synchronous workload. Five-second runs are smoke measurements and do not establish long-term cleanup stability, a maximum accepted request rate, a production latency bound or a warm-hit regression budget. There are no repeated baseline noise measurements yet. The Vinyl-directory resolver alternative, embedded registry links and full production Vary distributions remain explicit comparisons rather than claimed results.

A production HTTP run with 1,000,000 prefilled 4 KiB objects and a 32 MiB resident budget filled in 86.8 s. One `site` purge completed in 7,459.86 ms with twelve readers and two writers active for the first second; the purge continued after that activity stopped. Responses had zero byte/status errors. The API reported one successful purge and 1,000,006 live kills, including registrations at the boundary. Registry pointer slots occupied 16,777,216 bytes. The single observation is not a latency distribution or an accepted budget. It was taken on the build of that date, which purged by walking the tag's objects; the current build purges by generation, so the same command no longer repeats this measurement. The command was `HOGAN_LIB=/hogan/.work/hogan-production/libhogan.so HOGAN_VMOD_DIR=/hogan/.work/hogan-production HOGAN_LOAD_TIMEOUT=900 scripts/docker-mixed-load.sh 32M 1000000 1 0.1 hogan`.

A second million-object run filled in 87.8 s and completed its purge in 7,525.47 ms, also with zero response errors. After load stopped, the added drain check verified all 2,000,012 obsolete memberships were deleted, the writer queue was empty and the expiry inbox was drained, in 18.23 s of drain observation. The `HOGAN_LOAD_DRAIN` switch that enabled this check was removed with the index. Each object in this driver carries exactly two distinct tags, so its expected cleanup count is twice committed saves minus surviving live objects. This establishes eventual cleanup for these two runs; sustained tagged churn at production scale still needs its own workload and allowance.

An `objects=1000` tagged-churn run completed 26 purges at 4.98/s with zero response errors while Vinyl nuked 34,875 objects to maintain its cap. Cleanup removed all 118,570 obsolete memberships and drained both write and expiry queues within 1.02 s after load stopped. This exercises the normal cap-removal path with tagged objects and confirms the resolver adds no permanent references that prevent nuking.
