# Disk tags

Disk tags are experimental and disabled by default. The correctness tests and measurements below support the prototype contract; production resource and latency acceptance work remains open.

Disk tags use the Hogan extension and its matching VMOD, built against the patched Vinyl revision pinned by `scripts/docker-test.sh`. Load the extension with `-E`, enable a stored response header with `tags=`, and import the VMOD from the same build output directory. The harness applies the Vinyl publication-event and waiting-list patch; an unpatched Vinyl build does not provide this contract.

```
vinyld -E /opt/hogan/libhogan.so \
    -s hogan=hogan,/var/lib/hogan,2G,tags=X-Cache-Tags
```

```vcl
import hogan from "/opt/hogan/libvmod_hogan.so";

sub vcl_backend_fetch {
    hogan.begin_fetch("hogan");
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

Restrict purge requests to trusted callers in your deployment VCL. The store argument is its `-s` identifier. There is no cross-store operation or soft-purge API. Ordinary hits require no VMOD calls.

Enabling tagging on an existing database, or changing the configured tag header, clears its cached objects and derived indexes before restoration. Hogan persists the configuration with that reset and preserves its ID high-water mark. This avoids serving old header-tagged objects that were never indexed under the new configuration. Disabling tags records the disabled state; enabling them again also resets the cache.

The configured response header contains comma-separated, case-sensitive ASCII HTTP tokens, for example `X-Cache-Tags: product-123, catalogue`. Whitespace around tokens is allowed. Empty tokens, repeated header fields, embedded zero bytes and invalid token characters reject reusable tagged publication. `foo`, `Foo` and `foobar` are different tags. The current limits are 512 tokens and 16 KiB per header, 16 MiB of pending membership allocations per store, 4,096 active captured backend tasks and sixteen waiting or running purge jobs per store. Bounds include pending descriptors and tag bytes; allocator bookkeeping costs additional memory.

`begin_fetch()` captures the purge counter before origin access. Repeat calls within a backend task preserve its first counter. Task finalization removes its busyobj association before freeing the state; a retry after task rollback captures again. The prototype uses a conservative store-wide counter: any intervening tag purge rejects an older tagged fetch, including a purge of an unrelated tag. It does not maintain unbounded per-tag purge history. A tagged result without capture is served to its originating request but is unavailable for cache reuse. Private responses are excluded.

Tagged responses allocated in Transient, including short-lived responses and allocation fallbacks, are also unavailable for reuse. The storage-neutral publication event rejects them before visibility; insertion removes their newly acquired expiry reference. This preserves invalidation coverage without maintaining a second registry for Transient objects. Ordinary 304 header merging retains the source tags, and a dying revalidation source cannot publish a reusable replacement.

## Completion and recovery

`invalidate()` returns true only after the loader has completed successfully, matching live objects have been marked dying, every matching recovery `meta` record has been deleted through the ordered writer, and the WAL has been synchronized. It returns false while loading, on invalid arguments, when the bounded job queue is full, or when the operation cannot complete. A failed operation may already have invalidated some objects; repeating it is safe. False is never an acknowledgement of completion.

A response selected before completion may finish. Later lookups cannot select the invalidated object. The Vinyl patch applies this check to requests rushed from a busy waiting list as well. Purging does not read bodies or remove body records while existing readers can need them. Final object destruction retains responsibility for body deletion.

The purge worker takes a RocksDB snapshot and copies matching pending IDs under the publication ordering mutex, then releases it before scanning. The writer retains pending memberships until their atomic save commits. Each selected membership therefore appears in the snapshot, the pending copy, or both. New tagged publications must validate their captured counter against the incremented counter. Registry entries hold raw pointers protected until expiry removes its reference; resolving an ID obtains a temporary object reference with a nonblocking objhead-lock attempt.

A per-object invalidation flag and metadata stripe prevent delayed save and TTL/ban producers from recreating deleted metadata. Writer fences acknowledge completed operations, rather than an empty queue. Each purge deletion batch is bounded, and the final WAL sync follows the fence. Ordinary saves retain their existing `sync=` behavior. This purge protocol requests power-loss durability from RocksDB; process-kill tests alone do not demonstrate hardware power-loss behavior or change the durability of unrelated ban, expiry or URL-purge operations.

## Storage and resource accounting

Format 4 adds `tag_objects` and `object_tags` column families. Membership publication shares the batch that writes `meta`, `fixed` and `body`. The fixed record's reserved flag byte records whether the object has tags. Existing incompatible object formats are cleared according to Hogan's format-reset policy; IDs retain their durable high-water mark.

Tag-ordered keys never enter the array of ID-keyed range-deletion families. Obsolete memberships are reclaimed lazily from a consistent view of committed primary metadata, including tags that are never purged again. Missing runtime registry entries alone cannot establish that a membership is obsolete. After a write that deleted primary metadata commits (an object's deletion by expiry, URL purge, replacement or cap nuke, or a tag purge), the writer queues the deleted ids for a background worker. The worker checks in a snapshot that each id's metadata is gone and removes both directions of its memberships through its `object_tags` entries, so cleanup cost follows the number of deletes and their tags, not the size of the index. The queue holds 65,536 ids (512 KiB). The worker sweeps the whole index once after the loader finishes, which covers the loader's own deletes and memberships an earlier process left behind, and again only when ids could not be queued or read: a burst larger than the queue, a range delete, or a read error. A sweep waits 100 ms first, so requests made in that window share it, and it alternates bounded batches with queued ids. Without deletes the worker does no work. Ids queued when the process stops are dropped; the next start's first sweep covers them.

The permanent stub is 48 bytes; its resident pointer lives in the 80-byte allocation wrapper. The shared-Vary dictionary keeps at most 4,096 exact encoded strings and 1 MiB including its table allocations; saturation falls back to inline bytes. Disk records retain raw Vary encodings. Dictionary entries remain valid for process lifetime, including late object destruction after storage close. `scripts/docker-layout.sh` verifies the allocator classes in the Docker build: 48→48, 56→64, 72→80 and 80→80 requested→allocated bytes. These are structure and allocator measurements, not total service RAM measurements.

The RAM size continues to cover resident bodies and headers. The pointer-only registry, pending tags, worker buffers, tag memtables, index cache blocks and RocksDB compaction output add costs outside that size. The physical disk reserve adds tag memtable and pending-publication room and twice RocksDB’s estimated live index bytes; directory scans include all database files, and forced flushes include both index families. The logical live-byte target still describes primary records. Existing untagged disk-cap measurements do not establish tagged churn capacity. The registry grows by shard at 75% occupancy and releases an empty shard's pointer array; partially populated shards retain capacity. `g_tag_registry_bytes`, `g_tag_pending_bytes`, `g_tag_purge_jobs` and the tag save, purge and cleanup counters expose these costs and work.

## Validation and measurements

Run all builds in the documented Docker environment, with separate debug, production and ASan outputs:

```
scripts/docker-test.sh
HOGAN_DEBUG=0 scripts/docker-test.sh
HOGAN_ASAN=1 scripts/docker-test.sh
scripts/docker-test-tags.sh
scripts/docker-vary-test.sh
```

After `scripts/docker-test.sh` has built the non-ASan Vinyl output, run `HOGAN_IMAGE=hogan-build-tags:latest scripts/docker-layout.sh` to verify allocator classes against that build.

The standalone index test exercises exact matching, atomic publication, cancellation, replacement, snapshot enumeration and bounded cleanup after a live prefix. Its one-million-member run is an index measurement, not an HTTP purge latency measurement. The mixed workload accepts a built-in tag mode:

```
scripts/docker-mixed-load.sh 256M 100000 30 5 hogan
```

It reports request latency, completed purge rate, purge completion percentiles and scheduling delay. Run identical baselines and repeat at 20, 100 and 500 requested purges per second before drawing capacity conclusions. A growing scheduling delay means the synchronous driver cannot sustain its requested rate. Resource and latency budgets, eager-versus-lazy cleanup comparisons, directory-based ID resolution, hardware power-loss fault testing and full production workload measurements remain acceptance work; this prototype does not establish those results.

## Measurements from this worktree

Docker validation passed 90 debug tests, 65 production tests and 90 ASan tests, with no ASan reports. Each debug and ASan run includes the 89-test suite plus a separate writer-outage regression that checks failed invalidation, a successful retry after recovery and an immediate process kill. Other coverage includes exact tags, pending saves, a fetch crossing purge completion, a later busy waiter, 304 dependency reuse, tagged Transient fallbacks (including Hogan-backed Transient), two-store isolation, body eviction, restart, acknowledged-purge process kill, loader readiness, enabling tags on an existing database, lazy cleanup and ID-reservation rollback after a failed tag save. The standalone Vary dictionary also passed debug, production and address/undefined-behavior sanitizer runs.

A standalone one-million-membership index run took 3.34 s and peaked at 123,668 KiB RSS. Its reverse-index SST held 6,797,221 bytes and its forward-index SST 9,858,187 bytes. Reproduce with `HOGAN_TAG_MILLION=1 scripts/docker-test-tags.sh`. This measurement includes index construction and enumeration, and is distinct from the HTTP purge result.

The following short production runs used the same aarch64 OrbStack Docker environment, 32 MiB resident budget, 1,000 prefilled objects, 4 KiB bodies, twelve reader threads, two insertion threads and five seconds of mixed load. Every request returned the expected bytes. Each purge used tag `site`, shared by every object, and synchronized the WAL:

- Requested 5/s: completed 4.98/s; purge p50 25.40 ms, p95 33.98 ms, p99/max 35.89 ms; maximum scheduling delay 4.80 ms.
- Requested 20/s: completed 19.89/s; purge p50 17.14 ms, p95 28.66 ms, p99 31.34 ms, max 32.41 ms; maximum scheduling delay 5.75 ms.
- Requested 100/s: completed 70.49/s; purge p50 13.43 ms, p95 22.09 ms, p99 26.61 ms, max 68.06 ms; maximum scheduling delay 1,468.76 ms.
- Requested 500/s: completed 72.09/s; purge p50 13.00 ms, p95 22.33 ms, p99 30.31 ms, max 66.03 ms; maximum scheduling delay 4,260.14 ms.

The last two runs saturated this synchronous workload. Five-second runs are smoke measurements and do not establish long-term cleanup stability, a maximum accepted request rate, a production latency bound or a warm-hit regression budget. There are no repeated baseline noise measurements yet. Eager-versus-lazy cleanup, the Vinyl-directory resolver alternative, embedded registry links and full production Vary distributions remain explicit comparisons rather than claimed results.

A production HTTP run with 1,000,000 prefilled 4 KiB objects and a 32 MiB resident budget filled in 86.8 s. One `site` purge completed in 7,459.86 ms with twelve readers and two writers active for the first second; the purge continued after that activity stopped. Responses had zero byte/status errors. The API reported one successful purge and 1,000,006 live kills, including registrations at the boundary. Registry pointer slots occupied 16,777,216 bytes. The single observation is not a latency distribution or an accepted budget. Reproduce with `HOGAN_LIB=/hogan/.work/hogan-production/libhogan.so HOGAN_VMOD_DIR=/hogan/.work/hogan-production HOGAN_LOAD_TIMEOUT=900 scripts/docker-mixed-load.sh 32M 1000000 1 0.1 hogan`.

A second million-object run filled in 87.8 s and completed its purge in 7,525.47 ms, also with zero response errors. After load stopped, the added drain check verified all 2,000,012 obsolete memberships were deleted, the writer queue was empty and the expiry inbox was drained, in 18.23 s of drain observation. Enable this check with `HOGAN_LOAD_DRAIN=60` on the preceding command. Each object in this driver carries exactly two distinct tags, so its expected cleanup count is twice committed saves minus surviving live objects. This establishes eventual cleanup for these two runs; sustained tagged churn at production scale still needs its own workload and allowance.

An `objects=1000` tagged-churn run completed 26 purges at 4.98/s with zero response errors while Vinyl nuked 34,875 objects to maintain its cap. Cleanup removed all 118,570 obsolete memberships and drained both write and expiry queues within 1.02 s after load stopped. This exercises the normal cap-removal path with tagged objects and confirms the resolver adds no permanent references that prevent nuking.
