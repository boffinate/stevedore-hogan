# Hogan compared to alternatives

This page compares three Vinyl Cache storage setups so you can choose the right one for your workload:

- **Vinyl Cache (malloc + xkey/cachetag):** Built-in RAM-only storage, with `vmod_xkey` or `libvmod-cachetag` for tag invalidation.
- **Vinyl + Fellow:** Persistent disk-backed storage using the Slash/Fellow stevedore.
- **Vinyl + Hogan:** Persistent disk-backed storage using Hogan and RocksDB, with built-in tag invalidation.

## Feature comparison

| Feature | Vinyl (malloc + xkey/cachetag) | Vinyl + Fellow | Vinyl + Hogan |
|---|---|---|---|
| Cache larger than RAM? | No | Yes | Yes |
| Cached objects survive clean restart? | No | Yes | Yes |
| Supports cache tagging? | Yes (RAM-only) | No* | Yes (native) |
| Cache tags survive clean restart? | No | No* | Yes |
| Works on unmodified Vinyl binaries? | Yes | Yes | Yes |
| Disk space allocation | None | Preallocated file | Grows dynamically (RocksDB) |
| Crash recovery model | Starts empty | Recovers log† | Starts empty (never resurrects purged objects) |

*\*Unmodified Fellow has no built-in cache tagging. Using `vmod_xkey` with Fellow keeps the tag index in RAM only, so tags are lost on restart. Persistent Fellow tagging with `libvmod-cachetag` currently requires patches to Fellow.*

*†Fellow recovers its on-disk log after a crash so cached data stays warm, but deletes and expiry updates are buffered in RAM before flushing (every 2 seconds by default). If the process crashes before a flush, a recently purged object can be served again on restart. Hogan avoids this by starting empty after any unclean stop.*

### When to choose each option

- Choose **Vinyl (`malloc`)** when your cache fits in RAM and a cold restart is acceptable.
- Choose **Vinyl + Fellow** when you want a disk-backed cache that stays warm across crashes as well as clean restarts, and you do not need persistent cache tagging or strict protection against unflushed purges after a crash.
- Choose **Vinyl + Hogan** when you want a disk-backed cache that survives clean restarts, built-in persistent cache tagging, and strict protection against serving purged content after a crash.

## Benchmark comparison (earlier snapshot)

> **Note:** These charts come from a December 2026 comparison campaign using an earlier Hogan build (`a9fbc09`), before Hogan's disk-backed `tag_gen`, 3-partition RAM tag filter, background reaper, and WAL-free write path were added. Use them as a rough architectural comparison, not as current Hogan performance limits.

Test setup: 15,000-byte response bodies on a 12-vCPU NVMe Linux host (8 CPUs for the cache container, 4 CPUs for the load generator, 31.2 GiB host RAM). In these charts:

- **A:** Vinyl + `malloc` + `xkey`
- **C:** Vinyl + Fellow + `xkey` (1 GiB RAM pool, 192 GiB preallocated store file)
- **E:** Vinyl + Hogan with native tags (512 MiB RAM pool, `disk=192G`)

### Total RAM by live objects

Both disk-backed backends keep RAM growth small as object counts reach millions, while `malloc` grows by ~20.6 KiB per 15 KB object and hits the host RAM guard at 1.25 million objects. At 4 million objects, Fellow used 4.42 GiB and Hogan used 2.89 GiB.

![Total RAM against live objects](images/chart1-ram.png)

### Disk usage by live objects

Hogan allocates disk space dynamically as objects are saved (15,327 bytes per 15,000-byte object at 4 million objects, close to raw body size). Fellow preallocates its store file up front (192 GiB in this run) and tracks internal usage at 20,480 bytes per object.

![Disk used against live objects](images/chart2-disk.png)

### Read latency (1 million objects)

On hot keys (20,000 objects fitting in RAM), all three setups show overlapping sub-millisecond p99 latency up to 30,000 GET/s. On uniform reads across 1 million keys (mostly disk reads for Fellow and Hogan), Hogan made ~0.96 device reads per GET (p99 0.15–0.29 ms at 30k GET/s), while Fellow made ~2.08 device reads per GET (p99 rising to 30 ms at 30k GET/s).

![Read latency against offered rate](images/chart3-read-latency.png)

### Purge coverage and latency impact

Each run purged a single tag covering 5% to 50% of 1 million objects while 64 workers refilled the purged keys and a paced reader sent 5,000 GET/s to untouched hot keys.

- **Refill time:** `malloc` refilled fastest (15.0 s at 50%), followed by Fellow (22.1 s) and Hogan (40.1 s), reflecting each backend's write rate.
- **Untouched hot-read p99 during refill:** Hogan kept untouched hot reads at 2.8–3.0 ms p99 throughout the refill, compared to 52–414 ms on Fellow + `xkey`.
- **Purge guarantee difference:** `xkey` walks matching objects in RAM and does not persist tags across restarts. Hogan records the purge generation durably and rejects older matching objects on lookup, reclaiming disk space later.

![Purge coverage and unaffected hot-read p99](images/chart4-purge-coverage.png)
