# Hogan compared to alternatives

This page compares three Vinyl Cache storage setups on one dedicated host:

- **Vinyl (`malloc` + `xkey`):** RAM-only storage with `vmod_xkey` tag invalidation.
- **Vinyl + Fellow:** Disk-backed upstream Slash/Fellow with `io_uring`, without a tag module.
- **Vinyl + Hogan:** Disk-backed RocksDB storage with native persistent tag invalidation.

## Feature comparison

| Feature | Vinyl (`malloc` + `xkey`) | Vinyl + Fellow | Vinyl + Hogan |
|---|---|---|---|
| Cache larger than RAM? | No | Yes | Yes |
| Cached objects survive clean restart? | No | Yes | Yes |
| Supports cache tagging? | Yes (RAM-only) | No* | Yes (built-in) |
| Cache tags survive clean restart? | No | No* | Yes |
| Works on unmodified Vinyl binaries? | Yes | Yes | Yes |
| Disk-space allocation | None | Preallocated file | Grows dynamically with RocksDB |
| Crash recovery model | Starts empty | Recovers on-disk log† | Starts empty |

*Upstream Fellow has no built-in cache tagging. Pairing Fellow with `vmod_xkey` keeps the tag index in RAM, so tags are lost on restart.*

*†Fellow recovers its on-disk log after a crash, but deletes and expiry updates are buffered in RAM before flushing. A crash before a flush can make recently purged content serve again after restart. Hogan starts empty after an unclean stop, so it does not resurrect purged content.*

### When to choose each option

- Choose **Vinyl (`malloc`)** when the working set fits comfortably in RAM and a cold cache after restart is acceptable.
- Choose **Vinyl + Fellow** when you need a disk-backed cache that stays warm across crashes and clean restarts, but do not need persistent cache tagging or strict protection from unflushed purges after a crash.
- Choose **Vinyl + Hogan** when you need dynamically growing disk storage, native tags that survive clean restarts, and a cache that starts empty after an unclean stop.

## Benchmark results

### Scope and method

The refreshed campaign ran from the morning of 28 December to the early hours of 29 December 2026 on a dedicated AMD Ryzen 5 PRO 3600 host with 31.2 GiB RAM and NVMe storage. Eight logical CPUs were pinned to the cache and four to the local origin and load generator. All accepted results use Vinyl 9.1.1 commit `0941fd91aa4ef6a4ad2fb39a1bcb8a2943669a29`, Hogan release `dbb410f1af0741c57a5cd111ba6cd1e2babb03ae`, clean harness `7e0f11bfb98cdbe2533fd4fa5a7b2f6c778e00de`, and image `sha256:127655401acd865df85fd09ecd04500b30940004b56bc74cf9e93e440808d1a2`, built on `sha256:8c9d88315521b99d09cf5d826c8555822f93790932ba1dc6ea1fc84e3688bd56`.

The main workload holds 1 million 15,000-byte responses, 20,000 hot keys, and four tags per object. Vinyl has a 32 GiB `malloc` limit. Fellow uses a 1 GiB RAM pool and a 192 GiB preallocated store with a 16,384-byte object-size hint. Hogan uses a 512 MiB body pool, 512 MiB RocksDB block cache, and a 192 GiB disk limit. Fellow ran upstream without a tag module; Hogan ran with native tags.

The main campaign paused between completed trials from 09:49 to 23:30 on 28 December while the server was used for other work. The saved image, source, hardware policy and harness fingerprints were verified before continuation. Each trial starts from a fresh store; measurements use the trial's internal windows, so the pause is excluded from timing.

All 49 main runs, eight memory trials, and their smoke checks passed. Every main population and memory trial used paced preparation: 8,000 starts/s for 1,000- and 15,000-byte bodies, and 1,024 starts/s for 128,000-byte bodies. Each fill was drained, verified by inventory and seeded probes, then measured. The rate controls scheduled starts, not a maximum ingestion measurement, so this page does not rank cold-fill speed.

An earlier unpaced, 64-worker Hogan sizing fill overflowed the production save queue at the 250,000-object checkpoint: 9,440 saves were refused for a full queue, and 8,503 unsaved objects were evicted. The new-object probe then missed 47 of its 1,000 keys. This is an admission limit under that load, not a verified capacity result. Those measurements are excluded from the figures; the fully matched paced retry passed its retention checks. The queue budget and retention checks were unchanged.

Read sweeps used matching calibration at least 25% above each offered rate. Uniform calibration at 37,500 GET/s supports the 30,000 GET/s uniform observations. Hot and origin calibration at 40,000 GET/s waited for generator workers and is excluded; 37,500 GET/s remains valid. Read and restart rows are repeated; capacity, purge, URL, and body-size rows are single trials unless marked otherwise. The results describe these configurations on this host, not maximum capacity or a universal ranking.

### Key findings

- **RAM and disk:** Fellow and Hogan both verified 4 million 15 KB objects using 2.7047 GiB and 2.8143 GiB of cache cgroup RAM. Hogan allocated 57.1307 GiB on disk; Fellow reported 76.2939 GiB used inside its 192 GiB store file. Vinyl reached 19.2949 GiB at 1 million objects, where the host-memory guard stopped the curve before 1.25 million objects.
- **Whole-cache reads:** At 30,000 uniform GET/s, Hogan held 0.239–0.246 ms p99 with 0.965 device reads/request. Fellow reached 29.060–35.793 ms p99 with 2.072 device reads/request. The highest hot-read p99 across the setups was about 0.351 ms.
- **Tag invalidation:** At 50% coverage, Vinyl + xkey reached 95% refill in 15.792 seconds with 0.639 ms untouched-read p99; Hogan reached it in 22.013 seconds with 3.174 ms p99. Hogan retains native tag history across clean restarts; Fellow has no tag workload.
- **Maintenance restarts:** Fellow and Hogan came ready for HTTP in 3.318–3.319 seconds and 4.351–4.354 seconds respectively, then passed complete retained-object audits. Vinyl was ready in 0.487–0.491 seconds but refilled from origin.

### RAM usage as the cache grows

Each point is cache-container RAM after paced preparation and drain, including charged file pages. The Vinyl curve ends at 1 million objects because the host guard deliberately stopped it before 1.25 million; it is not Vinyl's maximum capacity.

![Cache RAM by verified live objects](images/chart1-ram.png)

| Setup | Verified objects | Cache RAM (GiB) |
|---|---:|---:|
| Vinyl | 1,000,000 | 19.2949 |
| Fellow | 4,000,000 | 2.7047 |
| Hogan | 4,000,000 | 2.8143 |

### Disk usage and filesystem allocation

Fellow preallocates its configured 192 GiB store file. Its internal occupied-store counter reached 76.2939 GiB at 4 million objects. Hogan lets RocksDB allocate blocks as objects arrive and reached 57.1307 GiB. Vinyl uses no disk. The chart distinguishes Fellow's internal usage counter from Hogan's allocated filesystem blocks.

![Store usage and filesystem allocation by live objects](images/chart2-disk.png)

### Cache-hit latency and CPU cost

Uniform reads select random keys across all 1 million objects; hot reads repeat 20,000 keys that fit in RAM. Uniform does not mean a cold disk read, but it reaches beyond the disk stores' RAM pools and shows device traffic. Lines show mean p99 across valid trials and shaded bands show the observed range.

![Uniform and hot cache-hit latency](images/chart3-read-latency.png)

At 30,000 delivered GET/s, cache CPU and device reads were:

| Setup | Workload | Trials | Cache CPU (ms/request) | Device reads/request |
|---|---|---:|---:|---:|
| Vinyl | Uniform | 3/3 | 0.0312–0.0314 | 0.000 |
| Vinyl | Hot | 3/3 | 0.0310–0.0312 | 0.000 |
| Fellow | Uniform | 2/2 | 0.1060–0.1077 | 2.072 |
| Fellow | Hot | 2/2 | 0.0397–0.0408 | 0.000 |
| Hogan | Uniform | 2/2 | 0.0887–0.0892 | 0.965 |
| Hogan | Hot | 2/2 | 0.0320–0.0321 | 0.000 |

### Whole-cache read throughput

With 64 concurrent clients after tag replacement where supported, the chart reports achieved throughput rather than a concurrency-sweep maximum. Vinyl's driver lacked 25% calibration headroom, so its result is hatched and cannot identify Vinyl's limit. Fellow and Hogan met the headroom rule.

![Measured uniform read throughput with 64 concurrent clients](images/chart10-read-throughput.png)

| Setup | Achieved requests/s | Trials | Generator headroom |
|---|---:|---:|---|
| Vinyl | 165,877–167,218 | 3 | insufficient |
| Fellow | 43,594–47,051 | 2 | at least 25% |
| Hogan | 65,237–65,336 | 2 | at least 25% |

### Paced population preparation

All systems used the same 8,000 starts/s preparation schedule for the 15 KB main population. Inventory and probes passed after drain. The reported 7,992 objects/s response rate is the scheduled preparation result, not a durable-ingest ceiling or a cold-fill performance ranking.

![Paced population preparation](images/chart7-fill.png)

| Setup | Observed responses/s | Cache CPU (ms/object, including drain) |
|---|---:|---:|
| Vinyl | 7,992 | 0.150–0.151 |
| Fellow | 7,992 | 0.197 |
| Hogan | 7,992 | 0.150–0.153 |

### Tag and URL invalidation under load

The broad tag test purges 5%, 10%, 25%, or 50% of the million-object cache while 64 workers refill and untouched hot keys receive 5,000 GET/s. Fellow is absent because upstream Fellow has no tag invalidation. The values are one trial per point.

![Broad tag-purge refill and untouched-read latency](images/chart4-purge-coverage.png)

| Setup | Coverage | 95% refill (s) | Untouched p99 during refill (ms) |
|---|---:|---:|---:|
| Vinyl | 5% | 1.525 | 1.593 |
| Vinyl | 10% | 3.081 | 0.753 |
| Vinyl | 25% | 7.705 | 0.710 |
| Vinyl | 50% | 15.792 | 0.639 |
| Hogan | 5% | 2.104 | 5.669 |
| Hogan | 10% | 4.456 | 3.233 |
| Hogan | 25% | 11.456 | 3.366 |
| Hogan | 50% | 22.013 | 3.174 |

The complete 50% timeline retains post-refill latency spikes; it does not infer a recovery SLO from a late single-second sample.

![Untouched read latency throughout the full 50% tag-purge window](images/chart9-purge-timeline.png)

For URL invalidation, each group performs ten serial native URL purges and ten refills while hot reads run at 5,000 GET/s. The highest observed p99 across the tested rates and setups was about 0.085 ms, with one trial per point.

| Setup | 5 groups/s p99 (ms) | 50 groups/s p99 (ms) |
|---|---:|---:|
| Vinyl | 0.070 | 0.077 |
| Fellow | 0.075 | 0.085 |
| Hogan | 0.069 | 0.081 |

![Untouched read latency during native URL invalidation](images/chart5-url-replacement.png)

### Clean maintenance restarts

Traffic is drained before a clean stop and restart. Disk stores then receive a shuffled retained-object audit with origin refused; Vinyl refills from the local origin. These are clean-maintenance results, not crash tests.

![Clean stop and startup readiness](images/chart6-restart.png)

| Setup | Clean stop (s) | Ready for HTTP (s) | Full retained audit / cold refill (s) |
|---|---:|---:|---:|
| Vinyl | 5.936–6.037 | 0.487–0.491 | 29.937–29.981 (cold refill) |
| Fellow | 4.434–4.435 | 3.318–3.319 | 16.513–16.548 (retained audit) |
| Hogan | 4.234 | 4.351–4.354 | 13.328–13.481 (retained audit) |

### One-kilobyte and 128-kilobyte response bodies

The refreshed small-body trials use one million 1,000-byte objects and 100,000 128,000-byte objects. They retain the main storage budgets and use matching calibration. The table gives the highest offered 10,000 GET/s point; these are single trials and are not a configuration-tuning comparison.

![Uniform read latency for smaller and larger response bodies](images/chart8-body-size.png)

| Body size | Setup | Uniform p99 at 10,000 GET/s (ms) | RAM after fill/drain (GiB) |
|---|---|---:|---:|
| 1,000 bytes | Vinyl | 0.058 | 2.322 |
| 1,000 bytes | Fellow | 0.183 | 1.540 |
| 1,000 bytes | Hogan | 0.142 | 1.292 |
| 128,000 bytes | Vinyl | 0.097 | 12.603 |
| 128,000 bytes | Fellow | 0.564 | 1.188 |
| 128,000 bytes | Hogan | 0.411 | 0.855 |

### Four-million-object memory allocations

The memory follow-up uses two trials for each configuration, 4 million 15 KB objects, and 20,000 hot keys. Fellow retains no tag module; every Hogan arm retains native tags and its reaper. Read throughput is achieved at 64 clients, not a concurrency-sweep maximum. Ranges are observed minima and maxima, not confidence intervals.

Hogan labels give body/header and block-cache budgets in MiB; these are component budgets, not process limits. RAM during reads is the median from the same window as the throughput measurement. The sampled maximum covers the whole trial, and closed-loop reads follow tag replacement on Hogan while Fellow has no tag phase.

![Memory and achieved read-throughput tradeoffs](images/chart11-memory-throughput.png)

| Setup | After-fill RAM (GiB) | RAM during reads (GiB) | Sampled maximum (GiB) | Achieved reads/s |
|---|---:|---:|---:|---:|
| Fellow | 2.700–2.705 | 2.861–3.035 | 2.870–3.061 | 44,436–47,174 |
| Hogan 512/512 | 2.763–2.798 | 3.369–3.535 | 3.381–3.545 | 58,401–58,430 |
| Hogan 320/64 | 2.525–2.536 | 2.708–2.734 | 2.718–2.764 | 46,179–46,224 |
| Hogan 320/512 | 2.524–2.527 | 3.157–3.195 | 3.165–3.204 | 57,806–59,260 |

### Released Hogan body sweep, 28 December 2026

The same released code, image, CPU placement, and fixed storage budgets also ran a separate one-trial body sweep from 128,000 bytes through 50 MiB. Vinyl uses the xkey baseline. The 128,000-byte anchor keeps 100,000 objects. Every larger cohort uses `floor(18.5 GiB / body size)` objects, leaving the harness's required memory reserve intact. Offered rates and client counts change by body size, so compare systems within a row. Hot sets contain at most 256 MiB of bodies.

The [canonical body benchmark list](../benchmark/comparison-bodies.list) and [reproduction instructions](../benchmark/README.md#overnight-comparison-through-50-mib) define the campaign. The table gives the highest valid matched uniform point. The 10,000 GET/s 128,000-byte uniform point is intentionally absent: Fellow and Hogan waited for generator workers and Vinyl lacked matching calibration headroom. p99 below 1,000 samples is sparse, so the charts and table use p50.

| Body size | Offered GET/s | Delivered MiB/s | Vinyl p50 ms | Fellow p50 ms | Hogan p50 ms |
|---:|---:|---:|---:|---:|---:|
| 128,000 bytes | 5,000 | 610.4 | 0.080 | 0.286 | 0.271 |
| 512 KiB | 2,000 | 1,000.0 | 0.168 | 0.431 | 0.505 |
| 2 MiB | 500 | 1,000.0 | 0.543 | 1.175 | 1.319 |
| 5 MiB | 200 | 1,000.0 | 1.353 | 2.074 | 2.471 |
| 10 MiB | 100 | 1,000.0 | 2.755 | 3.418 | 4.131 |
| 25 MiB | 40 | 1,000.0 | 6.711 | 7.735 | 8.940 |
| 35 MiB | 28.571 | 997.5 | 9.493 | 10.454 | 11.823 |
| 50 MiB | 20 | 1,000.0 | 13.459 | 14.778 | 17.008 |

![Uniform median cache-hit latency by body size](images/body-uniform-latency.png)

At valid uniform points near 1,000 MiB/s, Hogan's median is 12–21% above Fellow from 512 KiB through 50 MiB, and Hogan consumes 1.44–1.95 times Fellow's cache CPU per delivered MiB. Hot medians are close at the high-rate points, but this small working set is a distinct measurement. These are labelled body-sensitivity observations, not a capacity or parity claim.

![Hot median cache-hit latency by body size](images/body-hot-latency.png)

## Build options, workload settings, and reproduction

All measurements ran in Docker on the dedicated Linux host. The source lock, Docker build, and benchmark implementation are public in [benchmark/sources.lock](../benchmark/sources.lock), [benchmark/Dockerfile](../benchmark/Dockerfile), and [benchmark/README.md](../benchmark/README.md). Fellow's measured runtime process had `io_uring` enabled and active; Hogan's `tags=xkey` selects its tag-header format and does not load `vmod_xkey`.

Vinyl, Fellow, xkey and Hogan used `-O2 -g -fno-omit-frame-pointer`; RocksDB was linked statically with its production `-DNDEBUG` build. The build and per-run audits rejected debug instrumentation, unoptimized builds, a shared RocksDB dependency and mapped libraries that differed from the recorded image.

| Runtime setting | Value |
|---|---|
| CPU allocation | Cache: `0-3,6-9`; origin, driver, sampler: `4-5,10-11`; `GOMAXPROCS=4` |
| Host policy | `performance` governor, boost enabled, no swap |
| Main reads | 1,000, 5,000, 10,000, 20,000, 30,000 GET/s; 10-second settle and 30-second sweep |
| Main population | 1 million 15,000-byte bodies; 20,000 hot keys |
| Preparation | 8,000 starts/s for 1 KB and 15 KB; 1,024 starts/s for 128 KB |
| Repetitions | Vinyl reads 3; Fellow and Hogan reads 2; clean restarts 2; other main rows 1 |

The historical [comparison list](../benchmark/comparison.list) remains the canonical workload definition. To reproduce this paced campaign, use the documented derived-list command in [benchmark/README.md](../benchmark/README.md): it replaces the image tag and appends `--fill-rate 8000` to every normal row, except `calibration-body-128000` and `body-128000-*`, which receive `--fill-rate 1024`. The historical list alone is not an exact replay.

```sh
benchmark/make-sources.sh .work/benchmark/sources
benchmark/build-image.sh --ref dbb410f1af0741c57a5cd111ba6cd1e2babb03ae \
  --sources .work/benchmark/sources --tag hogan-bench:comparison-refresh
awk '
/^[[:space:]]*#/ || NF == 0 { print; next }
{
  $2 = "hogan-bench:comparison-refresh"
  rate = ($1 == "calibration-body-128000" || $1 ~ /^body-128000-/) ? 1024 : 8000
  print $0 " --fill-rate " rate
}' benchmark/comparison.list > .work/comparison-paced.list
export RUNS_ROOT="$PWD/.work/benchmark/runs"
export STORE_ROOT=/data/hogan-comparison/store
export CACHE_CPUS=0-3,6-9 LOAD_CPUS=4-5,10-11 LOAD_GOMAXPROCS=4
CAMPAIGN_FOREGROUND=1 benchmark/campaign.sh comparison .work/comparison-paced.list
```

Each accepted run starts from a fresh store, checks host idleness and CPU/image/harness fingerprints, and records its command, VCL, cache command line, binary identity, samples, logs, and analyzed summary. The campaign stops on failure or fingerprint drift and cleans its task resources after collection.
