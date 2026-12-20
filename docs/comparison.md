# Hogan compared to alternatives

This page compares three Vinyl Cache storage setups so you can choose the right one for your workload:

- **Vinyl (`malloc` + `xkey`):** Built-in RAM-only storage, with `vmod_xkey` for tag invalidation.
- **Vinyl + Fellow:** Disk-backed storage using the upstream Slash/Fellow stevedore (without a tagging module).
- **Vinyl + Hogan:** Disk-backed storage using RocksDB, with built-in persistent tag invalidation.

## Feature comparison

| Feature | Vinyl (`malloc` + `xkey`) | Vinyl + Fellow | Vinyl + Hogan |
|---|---|---|---|
| Cache larger than RAM? | No | Yes | Yes |
| Cached objects survive clean restart? | No | Yes | Yes |
| Supports cache tagging? | Yes (RAM-only) | No* | Yes (built-in) |
| Cache tags survive clean restart? | No | No* | Yes |
| Works on unmodified Vinyl binaries? | Yes | Yes | Yes |
| Disk space allocation | None | Preallocated file | Grows dynamically (RocksDB) |
| Crash recovery model | Starts empty | Recovers on-disk log† | Starts empty (never resurrects purged objects) |

*\*Upstream Fellow has no built-in cache tagging. Pairing Fellow with `vmod_xkey` keeps the tag index in RAM only, so tags are lost on restart.*

*†Fellow recovers its on-disk log after a crash so cached data stays warm, but deletes and expiry updates are buffered in RAM before flushing (every 2 seconds by default). If the process crashes before a flush, a recently purged object can be served again on restart. Hogan avoids this by starting empty after any unclean stop.*

### When to choose each option

- Choose **Vinyl (`malloc`)** when your whole working set fits comfortably in RAM and starting cold after a restart is acceptable. It is the simplest and fastest option.
- Choose **Vinyl + Fellow** when you want a disk-backed cache that stays warm across crashes as well as clean restarts, and you do not need persistent cache tagging or strict protection against unflushed purges after a crash.
- Choose **Vinyl + Hogan** when you want a disk-backed cache that grows dynamically on disk, survives clean restarts, includes persistent cache tagging across RAM and disk, and never brings back purged content after a crash.

## Benchmark results

### Key findings

- **RAM and disk:** Both Fellow and Hogan hold 4 million 15 KB objects (~57 GiB of response bodies) in under 3 GiB of RAM, where RAM-only Vinyl reached 24.1 GiB at 1.25 million objects. Hogan allocates disk space as the cache fills (57.1 GiB at 4 million objects) instead of preallocating a full store file up front.
- **Read latency and throughput:** RAM-only Vinyl is the fastest setup overall. On random reads spread across the whole cache at 30,000 GET/s (mostly hitting disk on Fellow and Hogan), Hogan held 0.25–0.26 ms p99 (0.97 NVMe reads per GET) while Fellow rose to 26–38 ms p99 (2.10 NVMe reads per GET). On hot objects served from RAM, all three stayed under 0.25 ms p99.
- **Tag invalidation:** Hogan gives you persistent cache tags across RAM and disk, while upstream Fellow has no built-in tagging. On a 50% cache purge, RAM-only Vinyl + `xkey` refills faster (14.6 s vs 22.1 s) with lower tail latency on untouched hot reads (0.56 ms vs 3.2 ms p99), while Hogan keeps tag history across clean restarts.
- **Clean restarts:** Both Fellow and Hogan restart warm for 1 million objects in about 3–4 seconds, avoiding a cold refill storm against your origin. Vinyl starts in 0.5 seconds, but starts completely empty.

### Test setup and scope

We ran these tests on 19–20 December 2026 on one dedicated Linux host (AMD Ryzen 5 PRO 3600 with 6 cores / 12 threads, 31.2 GiB RAM, NVMe SSD). Eight logical CPUs were pinned to the cache and four to the load generator and local origin. In the charts below, **Vinyl** means `malloc` + `vmod_xkey`, **Fellow** means upstream Fellow with `io_uring` enabled and no tagging module, and **Hogan** means Hogan with native tags enabled.

The main workload uses 1 million 15,000-byte responses (scaled up to 4 million in the capacity test), 20,000 hot keys, and 4 tags per object. Every main chart uses the same fixed storage budgets:

- **Vinyl:** 32 GiB `malloc` limit.
- **Fellow:** 1 GiB RAM pool and a 192 GiB preallocated store file (16,384-byte object-size hint).
- **Hogan:** 512 MiB body pool, 512 MiB RocksDB block cache, and a 192 GiB disk limit.

These measurements compare these specific configurations on a synthetic loopback workload (local origin, fixed response sizes, no TLS, no full-store eviction, and no crash simulation). They show how the three setups behave on this hardware rather than absolute maximum capacity or a universal ranking for every tuning. Read and restart trials are repeated; single-trial tests (capacity, purge coverage, URL purges, and body-size checks) illustrate behavior rather than fine-grained margins. Full build flags, commit hashes, and reproduction commands are in the [collapsible details section](#build-options-workload-settings-and-reproduction-commands) at the bottom of this page.

### RAM usage as the cache grows

Each point below shows total RAM used by the cache container (including OS file cache) after filling to that object count and letting background writes finish. RAM-only Vinyl climbed linearly to 24.09 GiB at 1.25 million objects, where the test stopped to leave host RAM headroom before the 1.5 million checkpoint. Both disk-backed stores scaled to 4 million verified objects in under 3 GiB of RAM: 2.72 GiB for Fellow and 2.93 GiB for Hogan.

![Cache RAM by verified live objects](images/chart1-ram.png)

A follow-up test at 4 million objects with 64 concurrent read clients showed how Hogan trades RAM for read throughput while keeping native tags active (Fellow ran without a tag module or preceding tag-purge mix):

- **Lean Hogan** (320 MiB body pool, 64 MiB block cache): 2.72–2.78 GiB RAM during reads at 47,400–47,900 reads/s, slightly lower RAM and slightly higher throughput than Fellow's 2.95–3.02 GiB at 45,100–46,100 reads/s.
- **Rebalanced or baseline Hogan** (320 MiB or 512 MiB body pool with a 512 MiB block cache): 3.21–3.43 GiB RAM during reads at 58,300–59,000 reads/s.

Tune Hogan's body pool and `blockcache=` for your working set and memory budget (see [Memory sizing and disk reads](memory.md)). The remaining charts on this page use the original 512 MiB / 512 MiB allocation.

### Disk usage and filesystem allocation

Fellow preallocates its configured store file up front, so its filesystem allocation stays flat at 192.01 GiB regardless of how many objects are cached (192 GiB was simply the file size configured for this run, not the minimum required for 4 million objects). Hogan delegates storage to RocksDB and allocates disk blocks dynamically as objects arrive. Vinyl uses no disk.

The left panel compares growth above an empty store using Fellow's internal usage counter against Hogan's allocated filesystem blocks (two different accounting methods); the right panel shows total filesystem blocks allocated. At 4 million objects, Fellow reported 76.29 GiB of occupied store space inside its 192.01 GiB file, while Hogan allocated 57.11 GiB on disk.

![Store usage and filesystem allocation by live objects](images/chart2-disk.png)

### Cache-hit latency and CPU cost

We tested two read patterns across 1 million 15,000-byte objects before any tag purges: random reads spread evenly across all 1 million keys (labeled **Uniform** in the charts, where most hits come from NVMe disk on Fellow and Hogan) and repeated reads of 20,000 popular keys that fit inside RAM (labeled **Hot**). Real traffic sits between these two extremes. Lines show the mean 99th-percentile latency (p99) across trials on a logarithmic vertical scale, and shaded bands show the observed min–max range. The 30,000 GET/s ceiling reflects the highest rate covered by valid load-generator calibration on this host, not the maximum capacity of any store.

On random whole-cache reads at 30,000 GET/s, Vinyl stayed at 0.100–0.113 ms p99 and Hogan held 0.253–0.261 ms p99, while Fellow climbed to 25.98–38.27 ms p99. The I/O column in the table below explains the gap: Fellow averaged 2.10 NVMe reads per GET compared with 0.965 for Hogan. On hot keys served from RAM, all three stayed under 0.25 ms p99 with zero disk reads, with Vinyl (0.10–0.11 ms) and Fellow (0.11 ms) slightly tighter than Hogan (0.12–0.24 ms) at 30,000 GET/s.

![Uniform and hot cache-hit latency](images/chart3-read-latency.png)

At 30,000 offered GET/s, cache CPU covers the whole cache cgroup across the measured trials:

| Setup | Workload | Trials | Delivered GET/s | Cache CPU (ms/GET) | NVMe reads/GET |
|---|---|---:|---:|---:|---:|
| Vinyl | Uniform | 3/3 | 30,000 | 0.0312–0.0315 | 0.000 |
| Vinyl | Hot | 3/3 | 30,000 | 0.0310–0.0312 | 0.000 |
| Fellow | Uniform | 2/2 | 29,970–30,000 | 0.1032–0.1093 | 2.099–2.100 |
| Fellow | Hot | 2/2 | 30,000 | 0.0396–0.0408 | 0.000 |
| Hogan | Uniform | 2/2 | 30,000 | 0.0883–0.0903 | 0.965 |
| Hogan | Hot | 2/2 | 30,000 | 0.0320–0.0331 | 0.000 |

### Whole-cache read throughput

To see how much read traffic each setup handles across the whole cache under concurrency (labeled **uniform reads** in the chart), 64 clients requested random keys from all 1 million objects as fast as they could (after the tag-replacement phases on Vinyl and Hogan; Fellow had no tag-replacement phase). Bars show trial means and whiskers show the observed range:

- **Vinyl:** 164,000–166,200 reads/s (hatched because the load generator lacked 25% headroom, so Vinyl can likely go faster with a larger driver).
- **Hogan:** 64,200–65,600 reads/s.
- **Fellow:** 43,900–48,400 reads/s.

This measures achieved throughput at 64 concurrent clients rather than a peak-RPS concurrency sweep.

![Measured uniform read throughput with 64 concurrent clients](images/chart10-read-throughput.png)

### Cold cache fill speed

This test measures how quickly 64 workers can populate an empty cache with 1 million 15,000-byte objects: 33,600–33,800 objects/s on Vinyl, 28,200–28,300 objects/s on Hogan, and 26,700 objects/s on Fellow. Both disk-backed stores keep response throughput above 80% of RAM-only Vinyl. Because Fellow and Hogan flush saved bodies asynchronously, background disk writes can finish after the last HTTP response is sent; inventory counts and read probes were verified after draining with origin fetches disabled.

![Cold fill response throughput](images/chart7-fill.png)

### Tag and URL invalidation under load

To test broad cache invalidation under live traffic, we purged tags covering 5%, 10%, 25%, or 50% of 1 million objects while 64 workers refilled the invalidated keys and untouched hot keys received 5,000 GET/s (one trial per point). Upstream Fellow is omitted because it has no built-in tag invalidation.

When half the cache (500,000 objects) was invalidated at once, RAM-only Vinyl + `xkey` reached 95% refill in 14.6 seconds with untouched hot reads at 0.555 ms p99. Hogan reached 95% refill in 22.1 seconds with untouched hot reads at 3.196 ms p99.

![Broad tag-purge refill and untouched-read latency](images/chart4-purge-coverage.png)

The two designs make different tradeoffs. `vmod_xkey` immediately expires indexed entries in RAM, while Hogan writes a new generation to RocksDB's memtable, checks generations on hits, and lets the background reaper clean up stale disk objects so tag history survives clean restarts. A successful Hogan purge updates RocksDB's memtable rather than calling `fsync`; a normal flush or clean stop writes it to disk, and any crash starts the store empty so purged objects can never return (see [What a successful purge means](disk-tags.md#what-a-successful-purge-means)).

Looking across the full 50% purge window (second-by-second p99 for untouched hot reads in a single trial), Hogan spiked briefly when the purge landed, held around 3 ms during the 22-second refill, dropped below 0.25 ms as soon as refill finished, and took roughly another 20 seconds to settle back to its ~0.06 ms baseline.

![Untouched read latency throughout the full 50% tag-purge window](images/chart9-purge-timeline.png)

For standard single-URL purges (tested at 50 and 500 URL purges/s with immediate refills alongside 5,000 hot GET/s, one trial each), all three setups behaved nearly identically, keeping untouched hot reads below 0.09 ms p99 (0.066–0.077 ms for Vinyl, 0.071–0.080 ms for Hogan, and 0.074–0.085 ms for Fellow).

### Clean maintenance restarts

For routine restarts, traffic is drained before stopping `vinyld` cleanly and starting it back up on the same store (two trials per setup; these tests do not simulate crashes). Both Fellow and Hogan restore 1 million objects and open HTTP ports in roughly 3–4 seconds, with Fellow starting slightly faster (3.3–3.4 s vs 4.1–4.2 s). Vinyl opens HTTP ports in 0.5 seconds, but its cache is completely empty.

To verify retention, a separate shuffled read audited all 1 million objects with origin fetches disabled on Fellow and Hogan, while Vinyl refilled all 1 million objects from the local test origin. Even against a fast local origin, refilling Vinyl took 29.5–29.9 seconds; against a real production backend, a cold restart takes much longer and pushes a traffic spike onto your origin. Note that Fellow also stays warm after crashes, whereas Hogan only restores after a clean stop (see [Persistence and restart](persistence.md)).

![Clean stop and startup readiness](images/chart6-restart.png)

| Setup | Clean stop (s) | Ready for HTTP (s) | Full retained audit / cold refill (s) |
|---|---:|---:|---:|
| Vinyl | 5.032–5.132 | 0.492 | 29.489–29.865 (cold refill) |
| Fellow | 3.934–4.435 | 3.319–3.424 | 16.537–16.598 (retained audit) |
| Hogan | 3.731–3.831 | 4.132–4.150 | 12.954–12.984 (retained audit) |

### Smaller and larger response bodies

To check how the same configurations behave outside the 15 KB main workload, we also ran random whole-cache read sweeps (labeled **Uniform p99** in the chart; one trial per point, up to 10,000 GET/s) with 1,000-byte bodies (1 million objects) and 128,000-byte bodies (100,000 objects, 2,000 hot keys). All storage settings stayed fixed from the main campaign, including Fellow's 16,384-byte object-size hint, so a Fellow setup tuned specifically for 1 KB or 128 KB responses could behave differently.

All three setups stayed well below 1 ms p99 at 10,000 GET/s in both sizes. On 1 KB bodies at 10,000 GET/s, Vinyl hit 0.056 ms, Hogan 0.145 ms, and Fellow 0.195 ms. On 128 KB bodies at 10,000 GET/s, Vinyl hit 0.096 ms, Hogan 0.397 ms, and Fellow 0.604 ms.

![Uniform read latency for smaller and larger response bodies](images/chart8-body-size.png)

Total cache container RAM after filling and letting background writes finish:

| Body size (bytes) | Objects | Setup | RAM (GiB) |
|---:|---:|---|---:|
| 1,000 | 1,000,000 | Vinyl | 2.329 |
| 1,000 | 1,000,000 | Fellow | 1.546 |
| 1,000 | 1,000,000 | Hogan | 1.291 |
| 128,000 | 100,000 | Vinyl | 12.613 |
| 128,000 | 100,000 | Fellow | 1.197 |
| 128,000 | 100,000 | Hogan | 0.920 |

## Build options, workload settings, and reproduction commands

<details>
<summary>Show exact commits, compiler flags, runtime settings, and reproduction commands</summary>

The main comparison tests three setups: Vinyl (`malloc` + `vmod_xkey`), upstream Fellow (no tag module or local patch stack), and Hogan (native tags enabled). The local origin sends the same four tags on every response in all three setups.

| Component | Source |
|---|---|
| Vinyl | `8b4fcbe36dc051d1dcdc43b8694de1a87633cd12`, unpatched |
| vtest2 | `075be0599d3602a81a193ef8471d26fcd38b1aae` |
| Fellow / Slash | `5c934c90d670f6cc98089ed6bcd2a2a2c26d1421`, upstream without the local patch stack |
| xkey / varnish-modules | `7abe0e2a59a685b4ea8626ff1a3fe9c60a037368` |
| RocksDB | 11.14.0, linked statically into Hogan |
| Hogan | `90c5543d3cc993392b537fb0230f73e223340766`; benchmark changes only |

Hogan's `tags=xkey` option selects the backend tag-header format; it does not load `vmod_xkey`.

Tarball checksums are in [sources.lock](../benchmark/sources.lock). [build-deps.sh](../benchmark/build-deps.sh), [build-hogan.sh](../benchmark/build-hogan.sh), and [build-rocksdb.sh](../scripts/build-rocksdb.sh) contain the full build recipes. All builds and tests ran in Docker on one dedicated Linux host; no Mac measurements appear here.

Vinyl, Fellow, xkey, and Hogan all built with the same `CFLAGS`:

```sh
CF='-O2 -g -fno-omit-frame-pointer'
```

The build image used GCC/G++ 15.2.0 (Ubuntu package `4:15.2.0-5ubuntu1`), Go 1.26.0, and liburing 2.14. `-g` keeps debug symbols while producing optimized binaries; Hogan used `HOGAN_DEBUG=0`. From `/src/vinyl-build`, Vinyl was configured with:

```sh
CFLAGS="$CF" ../vinyl/configure --prefix=/opt/vinyl --with-unwind \
  --enable-developer-warnings --disable-stack-protector --with-persistent-storage
```

From `/src/slash`, Fellow was configured against Vinyl's build headers:

```sh
inc='-I/src/vinyl-build/include -I/src/vinyl-build/lib/libvsc'
CPPFLAGS="$inc" CFLAGS="$CF $inc" VINYLSRC=/src/vinyl \
  ./bootstrap --prefix=/opt/vinyl --disable-stack-protector
```

Fellow's own compiler policy adds `-fno-early-inlining`. The build required `HAVE_LIBURING_H=1`, compiled `fellow_io_uring.c`, and linked `liburing.so.2`. Every measured Fellow run also verified open `anon_inode:[io_uring]` descriptors inside the cache process (recorded in `cache-evidence/io-uring-fds.txt`) and failed the run if runtime rings were missing. The cache container ran with `--security-opt seccomp=unconfined` and unlimited memlock so Docker did not block ring setup.

`vmod_xkey` was compiled directly from its VCC, VSC, and C sources with `-fPIC -DPIC -Wall -Werror` and the compatibility header pinned in `sources.lock` (full commands are in `build-deps.sh`).

RocksDB used its `static_lib` target (`DEBUG_LEVEL=0`, `-O2 -DNDEBUG -fno-omit-frame-pointer`), `PORTABLE=1`, `USE_RTTI=1`, `DISABLE_WARNING_AS_ERROR=1`, `EXTRA_CFLAGS='-fPIC -msse4.2 -mpclmul'` on x86-64, and the same extra C++ flags plus `-include cstdint`. Snappy was enabled. Jemalloc, tcmalloc, gflags, memkind, NUMA, benchmark targets, zlib, bzip2, LZ4, Zstd, the fast linker, and ccache were disabled. `ROCKSDB_USE_IO_URING=0` applies to Hogan's RocksDB build independently of Fellow's enabled `io_uring` support. The build script checks every RocksDB compile line for `-DNDEBUG`, rejects unoptimized/debug builds, and verifies static linkage and the exported API map.

The Go load driver was built without external modules or cgo:

```sh
CGO_ENABLED=0 GOFLAGS= GOPROXY=off GOTOOLCHAIN=local \
  go build -trimpath -o /opt/bin/driver .
```

The [Dockerfile](../benchmark/Dockerfile) records this build and its `go vet` check; image evidence records the compiler version and driver binary hash.

| Runtime setting | Value |
|---|---|
| Host | AMD Ryzen 5 PRO 3600, 6 cores / 12 threads; 31.2 GiB RAM; Samsung MZVL21T0HDLU-00B07 NVMe, ext4; Linux 7.0.0-44-generic; Docker 29.1.3, linux/amd64 |
| CPU allocation | Cache: `0-3,6-9`; origin/driver/sampler: `4-5,10-11`; `GOMAXPROCS=4` |
| CPU policy | `performance`, boost enabled, no swap |
| Main object body / population | 15,000 bytes; 1M for reads/purges/restarts; sizing checkpoints up to 4M |
| RAM baseline | `-s malloc=malloc,32G` |
| Fellow | `-E /opt/fellow/libvmod_slash.so -s fellow=fellow,/store/fellow.stv,192g,1g,16384` |
| Hogan | `-E /opt/hogan-static/libhogan.so -s hogan=hogan,/store/hogan,512M,memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey,disk=192G,objects=6000000` |
| Vinyl parameters | `debug=none`, `auto_restart=off`, `thread_pools=2`, `thread_pool_min=300`, `thread_queue_limit=1024`, `cli_timeout=600`; restarts also `startup_timeout=3600` |
| Object lifecycle | TTL 24h, grace 0, keep 0; only 200 responses stored; no HTTP compression |
| Seed | 20261211, deterministic body/key/tag layout |
| Hot keys | 20,000 keys untouched by coverage purges |
| Paced sweep | 1k, 5k, 10k, 20k, 30k GET/s; 10s settle + 30s measured per rate and key set |
| Tag replacement | 5 and 50 group purges/s; 10 keys per group; 5k hot GET/s; 60s per mix |
| Broad tag purge | 5%, 10%, 25%, 50%; 64 refill workers; 5k hot GET/s; 20s baseline + 180s after purge |
| URL replacement | Same groups/refills, ten serial native URL purges per group; no tag purge calls |
| Cold fill / closed loop | 64 fill workers / 64 read clients |
| Body sensitivity | 1,000 bytes × 1M objects; 128,000 bytes × 100k objects (2k hot keys); separate matching calibration |
| Repetitions | Three main read trials for Vinyl, two per disk store; two clean restarts per setup; other points one trial |

Within each read trial, uniform rates run in ascending order, followed by a hot-set warm-up and ascending hot rates. Latency is measured from the scheduled send time. Invalid phases are dropped rather than plotted, and every plotted paced read point passed driver calibration with at least 25% headroom above the offered rate. Line charts show arithmetic means across valid trials and shaded bands show observed min–max ranges (not confidence intervals). Mixed purge/refill phases have no independent concurrent-refill calibration. RAM is the cache cgroup's `memory.current`, including charged file pages. Each sizing checkpoint takes ten samples after fill and drain and checks inventory plus old/new key probes; a final shuffled read audits the last verified population with origin fetches refused (plotted RAM precedes that audit).

To reproduce from the repository root, install the Docker prerequisites from [benchmark/README.md](../benchmark/README.md) and run:

```sh
benchmark/make-sources.sh .work/benchmark/sources
benchmark/build-image.sh --allow-dirty --ref 90c5543d3cc993392b537fb0230f73e223340766 \
  --sources .work/benchmark/sources --tag hogan-bench:comparison-20261219-v4
export RUNS_ROOT="$PWD/.work/benchmark/runs"
export STORE_ROOT=/data/hogan-comparison/store
export CACHE_CPUS=0-3,6-9 LOAD_CPUS=4-5,10-11 LOAD_GOMAXPROCS=4
benchmark/campaign.sh comparison benchmark/comparison.list
```

On the measured host, with `HEAD` at the Hogan commit above, the exact commands were:

```sh
root="$HOME/hogan-comparison-20261219"
cd "$root/stevedore-hogan"
export DOCKER='sudo docker' BENCH_IMAGES="$root/images"
export RUNS_ROOT="$root/runs" STORE_ROOT=/data/hogan-comparison-20261219/store
export CAMPAIGNS_ROOT="$root/campaigns"
export CACHE_CPUS=0-3,6-9 LOAD_CPUS=4-5,10-11 LOAD_GOMAXPROCS=4
bash benchmark/build-image.sh --allow-dirty --sources "$root/sources" \
  --tag hogan-bench:comparison-20261219-v4
sudo fstrim -v /data
CAMPAIGN_FOREGROUND=1 bash benchmark/campaign.sh comparison-v4 benchmark/comparison.list
```

Twelve small smoke, URL-replacement, and lifecycle preflight checks passed before the measured campaign. Exact test arguments and run order are in [comparison.list](../benchmark/comparison.list); each non-comment line is passed to `benchmark/run.sh`. Every run starts from a fresh store, verifies host idleness and its CPU/image/harness fingerprint before starting, stops on failure or drift, and removes stores, containers, and workdir volumes afterward.

To regenerate the chart set from the analyzed runs:

```sh
benchmark/comparison-report.sh "$RUNS_ROOT" .work/comparison-charts xkey
```

Each run keeps its exact driver commands (`*.command.json`), VCL, `vinyld` command line, image/build identity, mapped-library hashes, per-request records, samples, logs, and analyzed summaries. The measured image was `sha256:5d32f1d061a6f4a711620f7d77bdbdb169c6e7c5ca338290e156e12c47740944`, built on base image `sha256:8c9d88315521b99d09cf5d826c8555822f93790932ba1dc6ea1fc84e3688bd56`. Its dirty source snapshot (`3a4e45f97571cd12ea5b70c99be5ea997386c92a`) differs from the pinned Hogan commit only under `benchmark/`; the Hogan implementation is unchanged. The first full Fellow read trial (`reads-Fellow-1`) recorded `io_uring_check=ok` and these ring descriptors:

```text
18 -> anon_inode:[io_uring]
19 -> anon_inode:[io_uring]
20 -> anon_inode:[io_uring]
21 -> anon_inode:[io_uring]
```

All eight Fellow runs in the main campaign passed this runtime check. Hot-cache and origin calibration points at 40,000 GET/s were excluded because slots waited for workers; their records remain in the evidence. Every plotted paced read-latency point is backed by valid matching calibration.

### Four-million-object memory allocations

The memory-tuning follow-up used image `sha256:5504543c965291e4f7aa54268e2b0347e2eeea507237252b1c60f0b6a26ba55a`, tagged `hogan-bench:memory-tuning-20261220`. Its Vinyl, Hogan, VMOD, and RocksDB binaries match the main campaign byte for byte; only the image metadata and benchmark source snapshot (`9343328edd360736e8bcc9a3e62c044df3add1ea`) differ. Source pins, compiler flags, host, and CPU placement are identical. All Hogan runs kept native tags, the tag filter, the reaper, 16 MiB memtables, and the same object and store limits; Fellow kept its 1 GiB RAM pool, 192 GiB store, and 16,384-byte hint with no tag module.

Each configuration ran twice from a fresh store. All eight runs passed, and both Fellow runs passed the runtime `io_uring` check with no tag module loaded. The workload used 4 million 15,000-byte objects and 20,000 hot keys. Because Fellow does not support tags, it skipped the tag-replacement mix before the unpaced read phase, while Hogan's unpaced reads included native tag-history checks. Reproduction commands:

```bash
image=hogan-bench:memory-tuning-20261220
bash benchmark/build-image.sh --allow-dirty --ref 90c5543d3cc993392b537fb0230f73e223340766 \
  --sources .work/benchmark/sources --tag "$image"
export RUNS_ROOT="$HOME/hogan-memory-tuning-20261220/runs"
export STORE_ROOT=/data/hogan-memory-tuning-20261220/store
common=(--type reads --objects 4000000 --hot 20000 --rates 30000
        --mix-rates 50 --mix-seconds 30 --sweep-seconds 30 --settle 10 --closed-seconds 30)
for trial in 1 2; do
  HOGAN_RAM=512M HOGAN_OPTIONS=memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey \
    bash benchmark/run.sh "baseline-$trial" "$image" hogan "${common[@]}"
  HOGAN_RAM=320M HOGAN_OPTIONS=memtable=16M,blockcache=64M,sst_index=partitioned,tags=xkey \
    bash benchmark/run.sh "lean-$trial" "$image" hogan "${common[@]}"
  HOGAN_RAM=320M HOGAN_OPTIONS=memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey \
    bash benchmark/run.sh "rebalance-$trial" "$image" hogan "${common[@]}"
  bash benchmark/run.sh "fellow-$trial" "$image" fellow "${common[@]}"
done
benchmark/comparison-report.sh "$RUNS_ROOT" .work/memory-comparison memory
```

One 20,000-object smoke test passed with the 320/64 MiB allocation before the measured runs. The read harness drains until background work settles, waits 5 seconds, and takes ten 1-second samples before probes and read traffic (which differs from the capacity curve's incremental fill and fixed 60-second drains). The tuning numbers above compare median cache-cgroup RAM during the unpaced read window with throughput from that same window. [memory-report.py](../benchmark/memory-report.py) generates the detailed tuning report; these follow-up results do not replace the original configurations in the charts above. Sampled maxima remain distinct from hard memory limits.

</details>
