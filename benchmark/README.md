# Benchmark harness

This directory measures Hogan, and the storage it is compared with, under a fixed and checked workload: RAM and store size as a cache fills, read latency and CPU at paced rates, replacement by tag purges, the effect of one broad purge, and how long a stop and a restart take. Every number comes with the evidence needed to check it, and a run that breaks one of the validity rules below says so instead of reporting a figure.

It is one harness with options. To measure something new, add an option or a run type here rather than copying the directory. Each run records the commit of Hogan it measured and the commit of the harness it ran, so a result can always be traced back to code.

The harness is built for a dedicated Linux benchmark host with at least 12 CPUs and a fast data disk. It also runs on a Mac with Docker (OrbStack or Docker Desktop) for checking that a run works, with smaller object counts and adjusted CPU sets; figures from such a run are not measurements.

## Contents

| File | Runs on | Purpose |
| --- | --- | --- |
| `sources.lock` | | Every third-party source: tarball, sha256, commit or version, repository. |
| `make-sources.sh` | host | Packs the third-party tarballs from local checkouts into a sources directory and checks them. |
| `check-sources.sh` | host | Checks a sources directory against `sources.lock` and RocksDB against a `rocksdb.pin`. |
| `build-image.sh` | host | Builds the image from a Hogan commit and the sources, then checks it and removes it if a check fails. |
| `Dockerfile`, `build-deps.sh`, `build-hogan.sh` | image build | Build Vinyl, upstream Fellow, xkey and cachetag, then RocksDB and Hogan, then the driver. |
| `inspect-static.sh` | image | Checks that `libhogan.so` links RocksDB statically and exports what it should. |
| `run.sh` | host | One run: starts the containers, runs `run.py`, stops the cache cleanly, collects evidence, cleans up, runs `analyze.py`. |
| `campaign.sh` | host | Runs a list of runs one after another, stopping on failure, drift or a busy host. |
| `campaign-example.list` | | A list that compares two builds, interleaved. |
| `cache-entry.sh`, `vcl.sh`, `stamp.py` | cache container | Start `vinyld` with the configuration's storage and VCL; keep a time-stamped copy of its log. |
| `run.py` | load container | The steps of a run type: origin, sampler, driver steps, checks. |
| `driver.go`, `go.mod` | load container | Origin and load driver in one program: layout, fill, reads, paced and closed-loop load, purges, validation. Standard library only. |
| `host.sh`, `stop-cache.sh` | containers | Facts about the Docker host; the timed clean stop at the end of a run. |
| `analyze.py` | analysis container or host | Tables, timelines, validity, repeatability and comparisons from run directories. Python 3 only. |

## Prerequisites

- Docker, Git, Bash and `sha256sum` on the host. Nothing else is installed on the host; every build and every run happens in containers.
- The base image `vinyl-cache-ubuntu-build:latest`, built as [docs/building.md](../docs/building.md#build-from-a-vinyl-source-tree) describes. `build-image.sh --base` names another.
- For `make-sources.sh`: local checkouts of Vinyl (with its `vtest2` submodule), Slash, libvmod-cachetag and varnish-modules that hold the locked commits. Nothing is fetched.
- On the benchmark host: a data disk for the stores, an idle machine, and the CPU sets below.

Every image, container and volume the harness creates is labelled `ai.ephemeral=true`. A run removes its containers, volumes and store when it ends, whether it passed or not; images stay until you remove them.

## Third-party sources

The image is built from tarballs only, and nothing is fetched while it builds: after the package layer, every build step runs without network access. The tarballs are not committed. `sources.lock` lists them:

| Source | Tarball | Why |
| --- | --- | --- |
| Vinyl 9.1.1 `0941fd91aa4e` with vtest2 `075be0599d36` | `vinyl-0941fd91a-vtest2-075be05.tar.gz` | The supported Vinyl release Hogan is built and tested against (`VINYL_COMMIT` in `scripts/docker-test.sh`). Built without patches. |
| Slash `5c934c90d670` | `slash-5c934c9.tar.gz` | Upstream Fellow storage, without the local cachetag/shutdown patch stack. |
| libvmod-cachetag 1.0.4 `120441fc70c9` | `cachetag-120441f.tar.gz` | Production cachetag VMOD and the xkey compatibility header. |
| varnish-modules `7abe0e2a59a6` | `varnish-modules-7abe0e2.tar.gz` | xkey. Only `vmod_xkey.c` and its `.vcc` and `.vsc` are built. |
| RocksDB 11.14.0 | `rocksdb-11.14.0.tar.gz` | The release in `rocksdb.pin`; Hogan links it statically. |

`make-sources.sh [DIR]` writes them into `DIR` (default `$BENCH_SOURCES`, or `.work/benchmark/sources`), then runs `check-sources.sh`. It packs each git source in a container from the base image, so the bytes, and the sha256 in the lock, do not depend on the host's git or gzip:

- Slash, cachetag and varnish-modules: `git archive --format=tar --prefix=<name>/ <commit> | gzip -n`, with the prefixes `slash/`, `cachetag/` and `varnish-modules/`.
- Vinyl: `git archive --prefix=vinyl/` of the Vinyl commit, with `git archive --prefix=vinyl/bin/vinyltest/vtest2/` of the vtest2 commit appended by GNU `tar --concatenate`, compressed with `gzip -9 -n`. A plain archive of Vinyl alone lacks vtest2.
- RocksDB: the release tarball at `ROCKSDB_URL` in `rocksdb.pin`, copied from `.work/distfiles/` (where `scripts/build-rocksdb.sh` keeps it) or `HOGAN_DISTFILES`. If it is not there, the script names the URL to download.

The checkouts default to siblings of this repository; `VINYL_CHECKOUT`, `SLASH_CHECKOUT`, `CACHETAG_CHECKOUT` and `VARNISH_MODULES_CHECKOUT` name others. A source changes by changing its line in `sources.lock` and making its tarball again; old and new images then differ, and so must their runs.

## Building an image

```sh
benchmark/build-image.sh                        # Hogan at HEAD, tag hogan-bench:<commit>
benchmark/build-image.sh --ref main --tag hogan-bench:a
benchmark/build-image.sh --ref my-change --tag hogan-bench:b
benchmark/build-image.sh --debug                # HOGAN_DEBUG=1, tag ...-debug
```

| Option | Default | Meaning |
| --- | --- | --- |
| `--ref REF` | `HEAD` | The Hogan commit to build, from `git archive`. Any commit whose tree builds against unpatched Vinyl; one with `patches/vinyl/` is refused. |
| `--tag TAG` | `hogan-bench:<12 hex>` | Image tag; `-dirty` and `-debug` are added to the default when they apply. |
| `--debug` | off | Build Hogan with `HOGAN_DEBUG=1`, which compiles in the debug-only `test_*` options. Only for runs that need them. |
| `--allow-dirty` | off | Build although a tracked file has changed or `benchmark/` has untracked files. A dirty build of `HEAD` builds the working tree's tracked files. |
| `--sources DIR` | `$BENCH_SOURCES` or `.work/benchmark/sources` | The tarballs. |
| `--base IMAGE` | `vinyl-cache-ubuntu-build:latest` | Base image. |
| `--no-cache` | off | Passed to `docker build`. |

The Hogan source comes from the commit, the harness files from the checkout, so two images from two commits run the same harness. The image's labels (`hogan.bench.*`) and `/opt/build-info.txt` hold the Hogan commit, the harness commit, whether either was dirty, whether Hogan is a debug build, the hash of `sources.lock` and the base image id. Every run copies them into its `run.txt`.

Vinyl, Fellow, xkey and RocksDB build in layers before the Hogan layer, so a second image of another Hogan commit reuses them and takes a few minutes. Everything is compiled with `-O2 -g -fno-omit-frame-pointer`. After the build, `build-image.sh` rejects the image, and removes it, unless:

- no compile line of Vinyl, Fellow, xkey or Hogan has `-O0`, `-fno-inline`, `-fstack-protector-all` or `-DDEBUG` (Slash's witness libraries, test drivers and log tool, which the image does not install, are exempt);
- without `--debug`, no line has `-DHOGAN_DEBUG`; with it, every Hogan object has it and nothing else does;
- every RocksDB compile line has `-DNDEBUG`;
- `libhogan.so` passes `scripts/check-build.sh`, exports the `hogan_tag_` functions declared in that build’s source map, needs no shared RocksDB, and the image has no RocksDB package.

Evidence goes to `.work/benchmark/images/<tag>/` (or `$BENCH_IMAGES`): the compile log, the lines each check found, package versions, binary hashes, linkage and the image id.

## Running

One run:

```sh
benchmark/run.sh <run name> <image> <configuration> [run.py arguments]
benchmark/run.sh smoke-hogan hogan-bench:a hogan --type smoke --objects 20000
benchmark/run.sh reads-fellow hogan-bench:a fellow --type reads
```

A campaign is a list of such lines, run one after another:

```sh
benchmark/campaign.sh <campaign name> <run list>
cat .work/benchmark/campaigns/<campaign name>/status
```

A list line is `<run name> <image> <configuration> [run.py arguments]`. To compare two builds, interleave them (A, B, A, B), as in `campaign-example.list`: a host drifts over hours and has occasional stray tail spikes, and an interleaved order spreads both over the two builds instead of loading them onto one. Before each run `campaign.sh` checks that nothing has drifted since the start (CPU governors, boost, online CPUs, the image ids, the harness files and commit) and that the host is idle (no more than `IDLE_MAX_BUSY_PERCENT`, 5%, of CPU time busy over five seconds, measured up to three times 20 s apart). It stops at the first failed run. It detaches from the terminal unless `CAMPAIGN_FOREGROUND=1`.

Only one run may use a host at a time; `run.sh` refuses to start if its ports are taken or its containers exist.

### Host settings

`run.sh` reads these from the environment and writes what it used to `run.txt`.

| Variable | Default | Meaning |
| --- | --- | --- |
| `RUNS_ROOT` | `.work/benchmark/runs` | Run directories. |
| `STORE_ROOT` | `.work/benchmark/store` | Directory for the per-run store, or `volume` for a Docker volume per run. On the benchmark host put it on the data disk. On a Mac, use `volume`: a host directory reaches Docker's virtual machine through file sharing. |
| `CACHE_CPUS` | `0-3,6-9` | CPUs of the cache container (`vinyld` alone), or `none`. |
| `LOAD_CPUS` | `4-5,10-11` | CPUs of the load container (origin, driver, sampler), or `none`. |
| `LOAD_GOMAXPROCS` | number of load CPUs, else 4 | `GOMAXPROCS` of the driver and origin. |
| `THREAD_POOLS`, `THREAD_POOL_MIN` | `2`, `300` | Vinyl thread pools. Keep `THREAD_POOLS` × `THREAD_POOL_MIN` at or above the clients of any closed loop. |
| `VINYLD_PARAMS` | | More `vinyld` parameters, `name=value,...`, after the defaults `cli_timeout=600` (so a slow stop or start is measured, not killed) and, for restart runs, `startup_timeout=3600`. A later value of the same parameter wins. |
| `WORKDIR_SIZE` | `2g` | The tmpfs holding the Vinyl workdir. |
| `CACHE_MEMORY` | none | Memory limit of the cache container. |
| `ANALYZE_MEMORY` | `8g` | Memory limit of the analysis container. |
| `HTTP_PORT`, `ORIGIN_PORT`, `CONTROL_PORT`, `CLI_PORT` | `29180`, `29181`, `29182`, `27182` | Ports on the host network. |
| `FRESHNESS_CHECK` | `1` | `0` drops Hogan's `stale()` calls from the VCL: a negative control that must fail on stale reads. |
| `DOCKER` | `docker` | For example `sudo docker`. |

The default CPU sets are those of a 12-CPU host: the cache gets eight CPUs, the load two cores with their hyperthreads. If a set names a CPU the Docker host does not have, `run.sh` does not narrow it or fail: it runs that container unpinned and writes `cpu_pinning=not honoured: ...` with the reason in `run.txt`, and `analyze.py` repeats it at the top of every table. When the two sets overlap, both containers stay pinned and the record says `not honoured`, naming the shared CPUs. `run.txt` also records the CPU sets the containers actually got. Such a run checks that things work; it is not a measurement. On a laptop, give sets it has, for example `CACHE_CPUS=0-5 LOAD_CPUS=6-9`.

## Configurations

Every configuration runs the same Vinyl binary with `-p debug=none -p auto_restart=off -p thread_pools=2 -p thread_pool_min=300 -p thread_queue_limit=1024` (`thread_pool_max` stays at its default of 5,000 per pool, so a store stall shows as latency rather than dropped sessions), a tmpfs workdir, TTL 24 h, grace 0 and keep 0. `vcl_backend_response` stores only a 200; any other status is abandoned and the client gets a 503, so a refused fetch cannot leave a cached error behind that would restore the object count of a lost object. `vcl_deliver` removes the `xkey` header.

| Configuration | Storage | Tags | Default settings | Variables |
| --- | --- | --- | --- | --- |
| `malloc-xkey` | `-s malloc=malloc,<size>` | xkey | `32G` | `MALLOC_SIZE` |
| `fellow-xkey` | `-E libvmod_slash.so -s fellow=fellow,/store/fellow.stv,<dsk>,<mem>,<hint>` | xkey | `192g`, `1g`, `16384` | `FELLOW_DSK`, `FELLOW_MEM`, `FELLOW_OBJSIZE_HINT` |
| `malloc-cachetag` | `-s malloc=malloc,<size>` | cachetag, direct representation | `32G` | `MALLOC_SIZE` |
| `fellow` | Same storage as `fellow-xkey` | none | `192g`, `1g`, `16384` | `FELLOW_DSK`, `FELLOW_MEM`, `FELLOW_OBJSIZE_HINT` |
| `hogan` | `-E libhogan.so -s hogan=hogan,/store/hogan,<RAM>,<options>,disk=<disk>,objects=<objects>` | Hogan's own | `512M`, `memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey`, `192G`, `6000000` | `HOGAN_RAM`, `HOGAN_OPTIONS`, `HOGAN_DISK`, `HOGAN_OBJECTS` |
| `malloc` | `-s malloc=malloc,<size>` | none | `32G` | `MALLOC_SIZE` |

The storage defaults are sized for the benchmark host. On a smaller host, lower `HOGAN_DISK` and `FELLOW_DSK` to fit the store's filesystem and `MALLOC_SIZE` to fit its memory: Hogan refuses a `disk=` larger than the filesystem, and `run.sh` then stops with exit 2 and the reason from the cache log. Hogan's other options keep Hogan's own defaults unless `HOGAN_OPTIONS` sets them. An empty `HOGAN_DISK` or `HOGAN_OBJECTS` leaves that option out. Per-run `run.py` flags `--hogan-objects N` and `--hogan-extra-options opts` let `campaign.sh` interleave runs with different object caps or options (such as `tag_filter=0`) on the same image. The exact `vinyld` command is in `cache-evidence/vinyld-command.txt`.

- **xkey.** The origin sends one header, `xkey: u00000123,g0000012,c25,site`, which xkey splits into four tags. `xkey.purge(tag)` is the hard purge: it sets the TTL of every object of the tag that is not busy to zero before it returns, and returns how many objects it reached. The VCL answers `PURGE` with `X-Purged: <count>`, and the driver checks the count against the keys carrying the tag. Both xkey configurations use the same xkey build, with `-Wall -Werror`.
- **Fellow.** Its effective tuning is read at start from `slash.get_tuning_json()` into `fellow-tuning.json`.
- **Hogan.** `tags=xkey` makes Hogan read the same header. `hogan.invalidate("hogan", tag)` returns true once the purge is recorded; false becomes a 503, which the driver retries every 100 ms until `--purge-timeout`. The VCL calls `hogan.stale()` in `vcl_hit` and `vcl_deliver` (restart) and `vcl_backend_refresh` (retry), so a purged object is never delivered, and passes a request on its last restart as [docs/disk-tags.md](../docs/disk-tags.md) asks.
- **malloc without tags** is for calibration: the driver's own limits, and Vinyl without any tag module. `PURGE` is answered 501, never faked.

## Run types

Every run starts a fresh cache on an empty store. The run type and its options are `run.py` arguments, given after the configuration.

| Type | Steps |
| --- | --- |
| `smoke` | Fill and verify; purge one coverage, one group and one unique tag and check the origin refetches and that every other key is still cached; a paced mix with group purges; a paced coverage purge with refill; the negative control; a refused fetch (purge one key without refilling it, read it with the origin refusing: the read must fail and the next read must fetch it exactly once); a `site` purge; a full shuffled read. On `malloc`, which has nothing to purge: paced and closed-loop reads with no origin fetch, a `PURGE` that must be refused with 501, and a full shuffled read. |
| `sizing` | Empty-cache sample, then for each checkpoint (`--checkpoints`, default 5k to 4M): headroom guard, fill to the checkpoint, a 60 s drain, a 5 s wait, ten one-second samples, inventory checks, and a seeded read of up to 1,000 old and 1,000 new keys with origin fetches refused. Then a shuffled read of every verified key with origin fetches refused and a coverage bitmap, and ten more samples. |
| `reads` | Fill to `--objects` (1M) and verify; uniform reads at each of `--rates` (1k to 30k GET/s); hot warm-up and residency capture; hot reads at the same rates (each `--settle` 10 s unmeasured and `--sweep-seconds` 30 s measured, drains between); a hot baseline at `--hot-rate` (5,000 GET/s) for `--mix-seconds` (60 s); two replacement mixes, `--mix-rates` 5 and 50 group purges per second with hot reads, each followed by a read of the replaced keys; a closed loop of `--closed-clients` (64) clients for `--closed-seconds` (30 s). |
| `purge` | Fill and verify, hot warm-up, then hot reads at `--hot-rate`: settle, `--baseline-seconds` (20 s) of baseline, one hard purge of `--coverage` (c05, c10, c25 or c50), `--after-seconds` (180 s) after it while 64 workers refill the purged keys in shuffled order. Then a drain, a read of the purged keys and of `--collateral-keys` (20,000) unaffected keys, both with origin fetches refused. |
| `calibration` | Fill and verify, uniform and hot paced sweeps (`--rates`), a closed loop of `--closed-clients` clients, then paced reads and a closed loop straight against the origin (`--origin-rates`). Run on `malloc`. |
| `ramcheck` | Fill and verify, read old keys back with origin fetches refused, purge the oldest `--ramcheck-groups` groups and check each purged key is refetched exactly once. On `fellow-xkey` the run fails unless the bodies were shown to be out of RAM: fewer objects in memory than in the cache, Fellow's disk reads rising by at least the old keys read, and the store device reading bytes meanwhile. Use more objects than Fellow's memory holds (200k with the defaults). |
| `restart` | `hogan` only. See below. |
| `fill-loss` | `hogan` only. Fill `--objects` with `--fill-workers` clients and bodies of `--body-size` bytes, at full speed or at `--fill-rate` fills a second, drain, then read every key back with origin fetches refused. Reports the fill rate in objects and MiB a second beside what the writer saved and the device wrote, how many origin fetches the fill took, queue waits and saves refused for a full queue, save operations and attempts minus save operations, and how many could not be served at the read-back. An object that was served but not kept is the measurement and does not fail the run, and neither does a duplicate origin request, which can also follow an internal restart; a failed request, a wrong body or an engine fault does. Raise `--body-size` to push the fill past what the disk takes. `--count-failed-fetches` is for a cache whose RAM is smaller than the bodies in transfer, where some fetches are expected to fail: a fill request that ends in a transport error, a response cut off part-way or a status other than 200 is counted instead of failing the run, and `fill-loss.json` and the report show the total with its split by kind and status code, a count of keys the origin never saw, and the cache's `MAIN.fetch_failed`, `MAIN.n_lru_nuked` and `MAIN.n_lru_limited`. A body of the full length with wrong content still fails the run. |
| `cold-purge` | Fill `--objects` (1M), warm `hot` (when `--coverage != site`), purge `--coverage` (`c50` or `site`) without refilling while pacing foreground `hot` reads across the purge/walk window, drain and measure cold dead-object RAM and disk, insert `--new-objects` (400k) under an object cap while pacing foreground `hot` reads, then probe exact retention of unaffected originals, new keys, and dead purged keys with origin fetches refused (plus a disjoint refetch check). |
| `old-objects` | Fill `--objects` (500k, >RAM) with optional `--extra-tags` (multi-scale unpurged tags), purge and refill every distinct group tag in `--old-refill-class` (`c25`), issue `--old-purges` (1.1M) distinct synthetic unrelated purges and wait for RocksDB flushes/compactions to settle, then run 30 s paced and closed-loop reads across (A) >RAM `uniform` stubs, (B) two-pass warmed RAM-resident never-purged `hot` keys, and (C) two-pass warmed RAM-resident `refilled` keys carrying `--old-refill-groups` distinct previously-purged group tags. |

For `fill-loss`, `fill_mib_per_s` measures response body bytes received, including partial bodies and error responses; `successful_mib_per_s` counts only complete validated responses. `attempted_mib_per_s` is full requested body volume divided by elapsed time and is not delivered throughput. `saved` counts save operations, while `attempts_minus_save_operations` is arithmetic, not a count of successfully served keys later lost. `saved_deletions` counts saved records deleted, `cancelled_saves` counts queue cancellations, and `n_lru_nuked` includes victims of either kind. Immediate readback can hit RAM-only objects and does not establish restart survival. A fill-loss run fails if pending work does not drain; idle unsaved objects do not count as pending work.

Every fill takes `--fill-rate N`, which starts N fills a second instead of filling as fast as the `--fill-workers` clients go. Compare two builds at the same offered rate below the rate both can sustain.

### Restart

`--type restart --objects N`:

1. Fill N objects and verify them as in `reads`.
2. Drain (up to `--stop-drain-seconds`, 300 s) until Hogan has no queue, pending tag work or nukes pending. Fail if work remains, or if unsaved bytes are nonzero and prevent the durability check.
3. Stop: `vinyladm stop` (timed as the child stop), then SIGTERM to the manager (timed until it exits). With `--restart-kill` (a negative control) the child is killed with SIGKILL instead, so the next start must empty the store and the run must fail.
4. Start the probe: a thread that, every `--probe-interval` (10 ms) on an absolute schedule, opens a new connection and asks for a different stored key (`k × 1000003 + 12345 mod N`), with the origin answering. It records refused connections, other connect errors, timeouts and HTTP statuses apart, whether the response was a hit (two transaction ids in `X-Vinyl`) and whether the body was right.
5. `run.py` creates `/vsm/restart-go`; `cache-entry.sh`, which supervises `vinyld`, writes the time to `/vsm/start-1` and starts a new `vinyld` on the same store in the same cgroup. That time is time zero.
6. Watch Hogan's restore counters every 0.2 s from the moment `vinylstat` can read them until `g_loaded` is 1 (at most `--restart-timeout`, 3600 s). The probe goes on for `--probe-tail` (10 s) more.
7. Drain, ten samples, then checks: `g_unclean_wipe`, `g_unclean` and the failure counters are 0, and `c_restored + c_restore_skip = N`. Then every key is read back in shuffled order with the origin refusing fetches; every one must come from the store.

`--second-restart-objects M` adds a second restart after the read-back, with `objects=M` in place of `HOGAN_OBJECTS`: drain, stop cleanly, start, and watch the restore without traffic (`second-restart.json`); nothing is read back. It measures the capacity scan cutting the store to the new limit, so give an M below N. It runs only when the first restore skipped the scan (`g_restore_scan` 1); otherwise the run notes why it did not. `--restart-synthetic-purges K` issues `K` distinct unrelated synthetic purges before the stop (waiting for RocksDB background flushes/compactions) to time `hogan_open()` with a populated `tag_gen` dictionary; `--restart-purge-tag cXX` additionally purges one coverage tag without refill before the stop to verify restore-time skipping and zero resurrections.

On Hogan's current code the store is restored before the child answers the manager, so the probe sees refused connections until the restore has ended and then only hits.

## Workload

`driver.go -action layout` prints the layout of a population; `run.py` saves it as `layout.json`.

- Object `id` has a body of `--body-size` bytes (15,000 by default, at least 64): a 64-byte line `id=<id> u=<v> g=<v> c=<v> s=<v>` naming the current version of each of its four tags, then bytes from a 1 MiB seeded random pool at an offset derived from the id and those versions. No compression. The driver checks status, the line and the whole body with one comparison.
- Tags, in one header: `u<id>` (unique), `g<id/10>` (ten consecutive ids), a coverage tag `c00`, `c05`, `c10`, `c25` or `c50`, and `site`.
- Each block of 200 ids holds 20 groups of ten, shuffled with a seeded generator. Ranks 1, 2-3, 4-8 and 9-18 go to `c05`, `c10`, `c25` and `c50`; ranks 19-20 go to `c00`, which no measured purge touches. At 1M that is 50,000, 100,000, 250,000, 500,000 and 100,000 keys.
- The hot set is `--hot` (20,000) ids drawn with a seeded generator from the `c00` keys, so coverage purges never touch it.
- Group replacement takes groups outside `c00` in a seeded order, so successive mixes use different groups.
- `--seed` defaults to 20261211. Each stream derives its own seed from the first eight bytes of `sha256("<seed>/<label>")`. Summaries print `stream_sha256`, `mix_groups_sha256`, `hot_sha256` and the coverage key hash, so two runs can be checked for identical work.

### Freshness

The origin keeps a version per tag. Before a purge, the driver asks the origin to advance the tag's version; after the cache acknowledges the purge, it records the new version as acknowledged. Every GET notes the acknowledged versions before it is sent and fails as stale if the body names an older version of any of its tags. Failed or mismatched purges, bad bodies, wrong status, a leaked `xkey` header and stale bodies all make the driver exit non-zero.

The smoke run includes a negative control: one purge is recorded as acknowledged without being sent, and the run fails unless the driver then reports exactly ten stale reads. For Hogan, a smoke with `FRESHNESS_CHECK=0` is a second control; it must fail on stale reads.

For the coverage purge in paced runs, the driver builds the shuffled list of affected keys and advances the origin's version before the run starts, so the purge leaves at its scheduled time; the moment it is sent is time zero of the purge timeline.

### Paced reads

The pacer computes each slot's time from the start, sleeps until about 1.5 ms before it and then yields until it is due, and hands the slot to a free worker. It never sends a slot early. If the pacer falls behind (for example when the driver's CPUs are saturated), it hands out the overdue slots as fast as it can; a slot sent more than 1 ms after its time is late, and one more than 1 s overdue when a worker takes it is recorded as missed instead of sent. Latency is reported from the scheduled time, with a missed slot counted as 1 s, and from the send time. `first_byte` is the time from the send to the arrival of the status line, and `first_body` to the first byte of the body, both for the requests that `from_send` covers; a closed loop has them under `measured`, beside `latency`. A body byte that came in the same segment as the headers is timed when the headers have been read. Every latency summary gives p50, p90, p95, p99, p99.9 and the maximum.

Paced reads start with 256 workers, each with a keep-alive connection. Idle workers form a stack and each slot goes to the one that went idle last, so at low rates a few connections carry all the requests and stay within Vinyl's `timeout_linger`. Handing slots round-robin over all workers instead lets each connection idle past `timeout_linger`, so every request goes through Vinyl's waiter and costs the cache more CPU. When every worker is waiting on a response, as in a store stall, the pacer adds a worker with its own connection rather than let a slot wait, up to 8,192 more. The other choices fail in known ways: a small fixed pool lets sends fall far behind during a broad purge, a large fixed pool raises cache CPU per request at high rates, and a new connection per overdue slot starves the driver's CPUs. Summaries report `read_workers_added`, `read_workers_at_end` and `slots_waited_for_worker`. A request that finds its idle keep-alive connection closed by the cache before any response byte is sent once more on a new connection and counted in `reconnects`.

### Raw records

Each driver step writes `raw/<step>.bin`: 40-byte little-endian records `sched, sent, done` (Unix ns, int64), `id` (int32), `status` (int16), `kind` (u8: 0 read, 1 group purge, 2 refill, 3 coverage or listed purge, 4 closed loop, 5 fill), `flags` (u8: 1 ok, 2 stale, 4 late, 8 missed, 16 in measured window, 32 xkey leak, 64 bad body, 128 purge count mismatch), `retries` (u16), `flags2` (u16: 1 sent by an added read worker), `obs` (u32: sum of observed versions for reads, objects reached for purges).

## Measurement rules

These hold in every run; a run that breaks one fails or marks the affected figures invalid.

- **Memory** is read from the cache cgroup's `memory.current` and `memory.stat`, and from RSS and PSS. `memory.peak` is a lifetime high-water mark and is never read.
- **Gauges** are read after a drain, in ten samples one second apart, never straight after a request.
- **Process identity.** Every capture records PID, `comm`, executable and start time of `cache-main` and the manager; a CPU delta across a changed process is refused.
- **CPU** of the cache is `cache-main`, the manager and the cache container's cgroup; the driver, origin and load cgroup are recorded apart. Cache CPU per request is divided both by `MAIN.client_req` and by the requests the driver sent in the same interval, because Vinyl adds to `MAIN.client_req` in batches and short windows get it wrong.
- **Windows.** Captures that walk page tables (PSS) or read the full counter set are taken before and after a measured window, never inside it; a window's CPU, I/O and counter deltas come from the one-second samples just outside it.
- **I/O** is read for the store's device only: its partition in `/proc/diskstats` and its whole disk in the cgroup's `io.stat`, never a sum over devices. When the store is not on a block device, the run says so and reports no I/O.
- **Exact fills.** Every fill fetches each key once: origin total = distinct = N, nothing fetched twice, `MAIN.n_objectcore` between N and N + `MAIN.threads` (each worker thread keeps one objcore allocated ahead of its next lookup), `MAIN.fetch_failed` equal to the fetches the origin refused.
- **Nothing lost.** No expiry, eviction or save failure is allowed: `n_expired` and `n_lru_nuked` are 0; for xkey, `g_keys` is N + N/10 + the coverage tags + `site`; for Fellow, its allocation and disk-read failure counters are 0; for malloc, `SMA.*.c_fail` is 0; for Hogan, `g_objects = N` and every allocation, save, write, ban, capacity, disk-full, too-big, unsaved, reload, tag and RocksDB error counter is 0, as is `g_write_failing`. A `fill-loss` run is the one exception: there the objects that were not saved or kept are what it measures, and only the fault counters must be 0.
- **Reads that must hit** run with the origin refusing fetches (500), so any refetch fails the step and is counted.
- **Origin accounting.** Each paced phase records origin fetches since its start, by coverage class and hot set: none for read sweeps, exactly ten per group purge in mixes, exactly the coverage's keys in a purge run.
- **Drains** wait until the engine has no work in hand (Vinyl's expiry mailbox; Hogan's write queue, pending tag work and pending nukes; Fellow's disk LRU work) and the object counts have not moved for two seconds. A drain that ends busy is listed under `drain_timeouts` as evidence of unfinished work.
- **Valid phases.** A paced phase is valid only if every measured slot was sent and answered with a correct, fresh body, no slot waited for a worker, at most 1% of slots were late, and the driver exited cleanly. Invalid phases keep their numbers with `valid: false` and the reasons, and support no performance claim. A closed loop is valid if no request failed or was stale.
- **Clean stop.** Every run ends with `vinyladm stop` and SIGTERM to the manager; a non-zero stop, a manager that does not exit, or a child death, panic or assert line in `cache.log` makes the run exit 4.
- **The image is what ran.** `run.sh` hashes every file the cache had mapped. Vinyl loads renamed copies of the `-E` library and the VMODs from its workdir; the run exits 6 unless each of those copies is one of the image's binaries and each library the configuration needs (`libhogan.so` and `libvmod_hogan.so`, `libvmod_slash.so`, `libvmod_xkey.so`) is among them. `run.txt` has the result as `mapped_library_check`.
- **One run at a time** per host, and an idle host before each run of a campaign.
- **Builds.** Only optimised, non-debug compiles are accepted unless the image was built with `--debug`, and then the run record says so.

Before each sizing increment, a headroom guard projects the RAM and store growth from the last interval's per-object slope (before the first interval: `--initial-slope-ram` 17,000 B for malloc, 4,096 B otherwise, and `--initial-slope-disk` 0 or 32,768 B), multiplies by `--guard-factor` (1.25), and ends the fill phase unless host `MemAvailable` stays at or above `--guard-mem-gib` (4 GiB) and the store's free space at or above `--guard-disk-gib` (50 GiB). The driver also checks both limits every 200 ms during a fill.

## Output

A run directory (`$RUNS_ROOT/<run>`) holds:

| File | Content |
| --- | --- |
| `run.txt` | The run's record: image, image id, Hogan commit and dirty flag, harness commit and dirty flag, debug build, configuration, storage settings, `vinyld` parameters, CPU sets asked for and obtained, whether pinning was honoured, memory settings, ports, run arguments, Docker host facts, clean-stop timing, exit codes. |
| `run.log` | `run.py`'s log. |
| `settings.json` | `run.py`'s arguments, including the store device it found. |
| `layout.json`, `hot-ids.txt` | The workload layout. |
| `samples.jsonl` | One line per second: cgroup memory, CPU, I/O and events; `cache-main`, manager and origin process figures; load cgroup CPU; store bytes by kind; host memory and disk; device counters; main, engine and xkey counters (the full set every fifth second). |
| `startup.json`, `idle.json`, `final.json`, `<step>-pre.json`, `<step>-post.json` | Boundary captures, with PSS. |
| `<step>.summary.json`, `<step>.command.json`, `<step>.stderr`, `raw/<step>.bin` | Each driver step's summary, command line, errors and raw records. |
| `<step>.drain.json`, `<step>.ten.json`, `<step>.inventory.json`, `cp-<n>.*` | Drains, ten-sample sets, inventory checks, sizing checkpoints. |
| `restart.json`, `second-restart.json`, `raw/restart-probe.jsonl` | Restart runs: stop and start times, restore watch, probe summary and every probe. |
| `negative-control.json`, `refused-fetch.json`, `purge-refused.json`, `ramcheck.json`, `fellow-tuning.json` | Results of the controls and special checks. |
| `result.json` | `ok`, every failure, notes, drain timeouts, sampler errors. |
| `cache.log`, `cache-stamped.log` | The cache's output; the second with the arrival time of every line. |
| `cache-evidence/` | `vinyld-command.txt`, `runtime.vcl`, `cache-env.txt`, `build-info.txt`, `mapped-libraries.txt`. |
| `store-evidence/` | RocksDB's `LOG` and `OPTIONS` files and a listing of the store, kept after the store is removed. |
| `stop.txt`, `stop-line.txt` | The clean stop. |
| `summary.json`, `table.txt`, `analyze.log` | `analyze.py`'s output. |

## Analysis

`run.sh` runs `analyze.py` on each run. It needs only Python 3 and can run again on the host:

```sh
python3 benchmark/analyze.py <run>                                # summary.json and table.txt
python3 benchmark/analyze.py --pairs <run 1> <run 2>              # repeatability
python3 benchmark/analyze.py --compare <run>...                   # tables side by side
python3 benchmark/analyze.py --claims <calibration run> <run>...  # claimable rates
python3 benchmark/analyze.py --builds <A runs>... -- <B runs>...  # two builds
```

- **Delivered rate** counts correct reads completed inside the measured window, so a cache building a backlog shows delivered below offered.
- **Mixes.** Group purges, their acknowledgements and their refills count only when scheduled inside the measured window.
- **Sweeps and claims.** Each run's table gives the highest clean rate per sweep (that rate and every lower one valid). `--claims` gives the highest claimable rate: valid in the run and with a valid calibration phase of the same set at 1.25 times the rate or more. It also flags a closed loop as limited by the driver when its throughput times 1.25 exceeds the calibration closed loop with the same clients.
- **Purge runs.** Time zero is the moment the purge was sent. The baseline is exactly the `--baseline-seconds` whole seconds before it. `until_95_refreshed` uses reads scheduled from time zero until 95% of the affected keys are refreshed, with missed slots at 1 s. A second is disrupted when its p99 from schedule exceeds 120% of the median baseline one-second p99 or fewer than 99% of its reads were served fresh; recovery is the start of the run of good seconds after the last disrupted one, provided at least five follow. A run with no disrupted second is undisturbed; one whose window ends without five good seconds after the last disruption is unfinished.
- **Repeatability.** `--pairs` gives 100 × |run 2 − run 1| / mean per metric, and a gap with the reason when either run failed or either phase is invalid.
- **Two builds.** `--builds` gives, per metric, every run's value, the mean per build, B's difference from A in percent, and each build's spread among its own runs. A difference is called a difference only when it is larger than both spreads.
- **malloc fit.** For the malloc configurations, RAM against object count is fitted with an intercept on 250k, 500k and 750k and tested at 1M and later; the estimate is then refitted over every verified checkpoint from 250k on.
- **Restart.** The `hogan: restored ...` lines of `cache.log` give the loader's own times (total, capacity scan, loading) beside the times the harness saw.

## What it does not do

- It does not run several measurements at once, share a host with other work, or judge a result from a single run: repeat a run and read the spread.
- It does not build or test Vinyl patches; Vinyl is always the unpatched commit in `sources.lock`.
- It measures nothing on a Mac or with CPU pinning not honoured; those runs check that the harness works.
- Left out on purpose:
  - Stopping the cache part way through a restore, many times over: there is nothing to stop part way, because Hogan restores the store before the child answers its manager, so a stop cannot arrive while a restore runs.
  - A separate script for alternating two builds: a campaign list in the order A, B, A, B does it.
  - Stopping the cache while clients are still reading or fetching. It needs a load that runs from before the stop until after it and ends on a signal from `run.py`, a record of what that load saw at the stop, and, for fetching clients, a check of exactly which new objects must come back after the restart.

## Other tools in this repository

`scripts/docker-test.sh` and the other `scripts/docker-*.sh` are the regression suites: run them for every change. `scripts/docker-mixed-load.sh` is a quick closed-loop exercise of reads, inserts and purges against a debug or production build in the test image, for seeing that a change behaves under load in a minute or two; it checks responses but measures nothing carefully. The [qualification tools](../qualification/README.md) check specific behaviour (gzip, capacity pressure, recovery from an empty store) without performance claims. Use this harness when a number matters: RAM per object, latency, CPU per request, purge cost or restart time, compared across builds or against Vinyl's own storage.

## Operator comparison

`comparison.list` defines the 15 KB capacity/read comparison, with `fellow` selecting upstream Fellow without xkey. Tag-purge tests apply to `malloc-xkey`, `malloc-cachetag` and `hogan`; requesting them for an untagged configuration fails. `--url-purge` on a `reads` run replaces each group purge with ten native URL purges and checks the same freshness and exact-refetch invariants. Its group acknowledgement covers all ten serial URL requests. `--mix-rates 0` omits replacement mixes.

The released Hogan 0.6.0 comparison used a paced copy of this list, built at `dbb410f` with the current Vinyl 9.1.1 source lock. It fills 15 KB and 1 KB cohorts at 8,000 objects/s and the 128,000-byte cohort at 1,024 objects/s. Those limits prepare identical verified populations at no more than roughly 128 MiB/s; they are not a maximum-ingest result. An unpaced fill overflowed Hogan's production save queue; paced preparation keeps the full retention checks and makes the comparison population reproducible. See the [comparison results](../docs/comparison.md) for the measurement and its limits.

Keep the checked-in list unchanged as the archived December 2026 run order. The historical image and evidence, rather than a current build from this list, reproduce its immutable result. To reproduce the released comparison, derive and retain an exact task list with its image tag:

```bash
image=hogan-bench:comparison-v0.6.0
benchmark/build-image.sh --ref dbb410f --sources .work/benchmark/sources --tag "$image"
awk -v image="$image" '
  /^[[:space:]]*($|#)/ { print; next }
  { rate = 8000; if ($1 ~ /^(calibration-body-128000|body-128000-)/) rate = 1024
    $2 = image; print $0 " --fill-rate " rate }
' benchmark/comparison.list > .work/comparison-v0.6.0.list
export RUNS_ROOT="$PWD/.work/comparison-v0.6.0-runs"
export STORE_ROOT=/data/hogan-comparison-v0.6.0/store
export CACHE_CPUS=0-3,6-9 LOAD_CPUS=4-5,10-11 LOAD_GOMAXPROCS=4
CAMPAIGN_FOREGROUND=1 benchmark/campaign.sh comparison-v0.6.0 .work/comparison-v0.6.0.list
benchmark/comparison-report.sh "$RUNS_ROOT" .work/comparison-v0.6.0-xkey xkey
benchmark/comparison-report.sh "$RUNS_ROOT" .work/comparison-v0.6.0-cachetag cachetag
benchmark/comparison-report.sh "$RUNS_ROOT" .work/comparison-v0.6.0-readme readme xkey
```

`--type lifecycle` fills and verifies, drains, times a clean stop and restart to HTTP readiness, then audits every retained key with origin fetches refused for disk stores. For malloc it refills the empty cache and verifies that the origin fetched every key once. Readiness is distinct from the subsequent audit/refill time, and the audit is a full shuffled read, not a restore counter. These runs test clean maintenance restarts, not power loss.

The comparison also includes 1 KB and 128 KB body sensitivity cohorts. Their populations differ from the main cohort; read `comparison.list` before interpreting them. Every Fellow run saves its open io_uring descriptors in `cache-evidence/io-uring-fds.txt` and fails its runtime check if none exist, in addition to requiring liburing at build time.

The campaign retains both `malloc-xkey` and `malloc-cachetag` for choosing the Vinyl baseline. Cachetag is release 1.0.4, built without demo diagnostics or test hooks; the namespace uses `interning=false` and other defaults. Both receive the same four-tag header and native URL purge handling. Cachetag registers the backend header, checks freshness at hit and delivery, and accepts a tag purge only on return code -1. Its live membership count is checked after a synchronous publication probe outside measured phases. The three main read trials per RAM baseline report their observed spread; the disk configurations retain two trials.

The published comparison uses xkey as the Vinyl baseline, which is also the plotting default. Both historical chart sets remain reproducible from the completed campaign:

```sh
benchmark/comparison-report.sh .work/benchmark/runs .work/comparison-cachetag cachetag
benchmark/comparison-report.sh .work/benchmark/runs .work/comparison-xkey xkey
```

Both sets label the selected RAM setup `Vinyl`; their reports retain the separate xkey/cachetag selection table. The comparison data is preserved in `libvmod-cachetag/docs/20261220_1032_report_xkey-comparison.md` in the sibling checkout. The plotting wrapper installs matplotlib only inside its disposable Docker image.

### Overnight comparison through 50 MiB

`comparison-bodies.list` runs only body-size sensitivity: one calibration and one read trial for each of the four configurations at each size. It leaves the published `comparison.list` reproducible. The 128,000-byte workload (125 KiB) supplies a fresh read reference, with the same population and hot set as the published point but a newly paced fill. The additional sizes use exact binary MiB and a population of `floor(18.5 GiB / body size)`. This leaves the required 4 GiB reserve under the harness's projected-memory check without changing the guard.

| Body bytes | Size | Objects | Hot keys | Offered GET/s | Fill / verification clients | Paced clients | Closed clients |
|---:|---|---:|---:|---|---:|---:|---:|
| 128,000 | 128 KB anchor | 100,000 | 2,000 | 1,000 / 5,000 / 10,000 | 64 | 64 | 64 |
| 524,288 | 512 KiB | 37,888 | 512 | 200 / 1,000 / 2,000 | 64 | 64 | 64 |
| 2,097,152 | 2 MiB | 9,472 | 128 | 50 / 250 / 500 | 64 | 64 | 64 |
| 5,242,880 | 5 MiB | 3,788 | 50 | 20 / 100 / 200 | 32 | 32 | 32 |
| 10,485,760 | 10 MiB | 1,894 | 25 | 10 / 50 / 100 | 16 | 16 | 16 |
| 26,214,400 | 25 MiB | 757 | 10 | 4 / 20 / 40 | 8 | 16 | 8 |
| 36,700,160 | 35 MiB | 541 | 7 | 2.857 / 14.286 / 28.571 | 6 | 12 | 6 |
| 52,428,800 | 50 MiB | 378 | 5 | 2 / 10 / 20 | 4 | 8 | 4 |

Storage budgets and Fellow's 16,384-byte hint stay fixed, so this compares the published configurations rather than configurations tuned separately for large objects. The hot sets contain at most 256 MiB of bodies. Uniform reads cover populations larger than the disk stores' RAM pools; they do not imply cold disk reads. Use measured device traffic to identify disk activity. Above the anchor, each side of the verification probe uses `floor(objects / 40)` keys; the anchor keeps its original 2% probe. The campaign omits capacity curves, restart tests and purge mixes. The remaining hot baseline uses the lowest offered rate for that cohort.

Population fills schedule 1,024 / 256 / 64 / 25 / 12 / 4 / 3 / 2 starts per second in table order, about 100–128 MiB/s, identically across all systems and matching calibrations. A local maximum-size unpaced preflight overran Hogan's default save queue and correctly failed inventory verification, so these fills prepare a verified read population rather than measure maximum ingestion capacity. The driver uses absolute start times; delayed workers can catch up in bursts, so the schedule is not a hard bandwidth limit. Reports show the schedule, elapsed time and achieved response throughput. A fill must drain and pass complete inventory plus read probes before measured reads. If a cohort still loses objects, reduce its scheduled fill rate for every configuration and calibration and rerun it from fresh stores; do not relax retention checks.

Matching malloc calibration runs cache and origin sweeps at 25% above each offered rate with the same body size, population, hot set, seed and worker bounds. `--read-grow-max 0` disables additional paced workers; `--verify-workers` bounds probe and hot-warm buffers. Idle side/refill workers are reduced to one. A slot that waits for a worker still invalidates its phase. The report leaves unsupported latency points as gaps, shows medians and sample counts, flags p99 with fewer than 1,000 samples as sparse, and marks insufficient closed-loop calibration without attributing the limit to a component. At 2 GET/s for 30 seconds, p99 is the maximum of only 60 samples.

Reuse the released comparison image above for this list. If running this suite alone, build the same clean release image with `--ref dbb410f`; do not use a dirty body-only image. Set the normal host environment from [Running](#running), including disjoint CPU sets, a data-disk `STORE_ROOT`, and a separate `RUNS_ROOT`. Start only when the dedicated host is free; the existing campaign idleness and drift checks remain active. The 40 runs have about four hours of timed windows and about 105 minutes of scheduled fills, plus drain, probes, sampling, container setup and host checks. The largest malloc calibration needs about 27.3 GiB available under the default preflight guard; allow additional startup headroom rather than treating that projection as a safe operating floor. Check host headroom before launch; do not lower guards to force a run to fit.

```bash
image=hogan-bench:comparison-v0.6.0
# If this is a standalone run, build the identical release image once:
# benchmark/build-image.sh --ref dbb410f --sources .work/benchmark/sources --tag "$image"
export RUNS_ROOT="$PWD/.work/benchmark/body-runs"
export STORE_ROOT=/data/hogan-comparison-bodies/store
export CACHE_CPUS=0-3,6-9 LOAD_CPUS=4-5,10-11 LOAD_GOMAXPROCS=4
awk -v image="$image" '
  /^[[:space:]]*($|#)/ { print; next }
  { $2 = image; print }
' benchmark/comparison-bodies.list > .work/comparison-bodies-v0.6.0.list
```

First check that maximum-size bodies work with short runs on the same image. These validate the harness and retention, not latency claims. Use new run names/directories for every attempt:

```bash
preflight=(--body-size 52428800 --objects 40 --hot 5 --probe-keys 10
           --fill-workers 4 --fill-rate 2 --verify-workers 4 --read-workers 8 --read-grow-max 0
           --side-workers 1 --refill-workers 1 --closed-clients 4
           --settle 1 --sweep-seconds 3 --closed-seconds 3 --drain-seconds 30)
benchmark/run.sh body-preflight-calibration "$image" malloc --type calibration \
  "${preflight[@]}" --rates 1.25,2.5 --origin-rates 1.25,2.5
for config in malloc-xkey malloc-cachetag fellow hogan; do
  benchmark/run.sh "body-preflight-$config" "$image" "$config" --type reads \
    "${preflight[@]}" --rates 1,2 --hot-rate 1 --mix-seconds 3 --mix-rates 0
done

CAMPAIGN_FOREGROUND=1 benchmark/campaign.sh comparison-bodies-v0.6.0 .work/comparison-bodies-v0.6.0.list
benchmark/comparison-report.sh "$RUNS_ROOT" .work/comparison-bodies bodies
# Optional: select cachetag as the plotted Vinyl baseline.
benchmark/comparison-report.sh "$RUNS_ROOT" .work/comparison-bodies-cachetag bodies cachetag
```

The foreground campaign stops at the first failed run and returns only after it finishes. Its status is in `$CAMPAIGNS_ROOT/comparison-bodies-v0.6.0/status` (default `.work/benchmark/campaigns/comparison-bodies-v0.6.0/status`). The report requires all body campaign summaries and one recorded image identity. Keep results in `.work/` until reviewed. The historical results in `docs/comparison.md` remain unchanged until new measurements exist.

### Comparing memory allocations

`memory-report.py` compares two trials each of untagged Fellow and three Hogan allocations at four million 15,000-byte objects. It pairs RAM measured during the 64-client read window with that window's throughput, and also reports after-fill RAM, sampled maximum RAM, paced latency, CPU and device reads. Fellow's unsupported tag mix remains absent. All eight runs must pass and share an image and workload.

On an idle benchmark host, use the same production image for these Bash commands. Each run starts with an empty store:

```bash
image=hogan-bench:comparison-v0.6.0
export RUNS_ROOT="$PWD/.work/memory-v0.6.0-runs"
export STORE_ROOT=/data/hogan-comparison-v0.6.0-memory/store
common=(--type reads --objects 4000000 --hot 20000 --rates 30000
        --mix-rates 50 --mix-seconds 30 --sweep-seconds 30 --settle 10 --closed-seconds 30
        --fill-rate 8000)
HOGAN_RAM=320M HOGAN_OPTIONS=memtable=16M,blockcache=64M,sst_index=partitioned,tags=xkey \
  bash benchmark/run.sh memory-smoke "$image" hogan --type smoke --objects 20000 --fill-rate 8000
for trial in 1 2; do
  HOGAN_RAM=512M HOGAN_OPTIONS=memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey \
    bash benchmark/run.sh "baseline-$trial" "$image" hogan "${common[@]}"
  HOGAN_RAM=320M HOGAN_OPTIONS=memtable=16M,blockcache=64M,sst_index=partitioned,tags=xkey \
    bash benchmark/run.sh "lean-$trial" "$image" hogan "${common[@]}"
  HOGAN_RAM=320M HOGAN_OPTIONS=memtable=16M,blockcache=512M,sst_index=partitioned,tags=xkey \
    bash benchmark/run.sh "rebalance-$trial" "$image" hogan "${common[@]}"
  bash benchmark/run.sh "fellow-$trial" "$image" fellow "${common[@]}"
done
benchmark/comparison-report.sh "$RUNS_ROOT" .work/memory-v0.6.0 memory
```

The memory runs use the same 8,000 objects/s initial fill as the released main comparison. It is a population-preparation rate, not an ingest-capacity claim; every run still drains, verifies inventory and probes, and retains the normal memory guards.

The Hogan labels on the RAM/throughput chart give body/header and RocksDB block-cache limits in MiB. They are budgets for those components, not process memory limits. Whiskers show the two-trial range, rather than a confidence interval or maximum-capacity claim.
