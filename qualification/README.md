# Qualification harness

These are the tools used to qualify Hogan for production on 8 December 2026. The first commit that added this directory holds them exactly as they ran in that campaign, so `git log -p qualification/` shows every change made since.

Everything here runs inside Docker on the benchmark server, never on a workstation. The drivers expect the built Hogan tree (with `.work/vinyl-prefix`, `.work/hogan-production` and `tools/hogan_cleanup_verify.py`) to be mounted read-only at `/hogan`, and this directory at `/qualification`.

## What each tool is for

Drivers with a test origin:

- `run_3m.py`: the 3 million object tagged qualification row. It fills the store, runs paced read waves with half and broad tag purges, kills and restarts the cache, checks every response against an external SQLite ledger, and finishes with an independent audit of the stopped store. `--rehearsal` runs the same steps with 3,000 keys.
- `run_3m_observed.py`: `run_3m.py` with added disk space, open-but-unlinked file and I/O sampling. It uses a 16 MiB block cache. The canary imports its controller.
- `run_3m_cache512.py`: `run_3m_observed.py` with a 512 MiB block cache.
- `run_canary.py`: a bounded canary with production-like traffic over 3,000 keys, five paced epochs, a planned origin outage and a planned child kill and restart. It is not a 3M sizing row. `--rehearsal` shortens each epoch to 1,200 reads.
- `gzip_probe.py`: eight keys requested with and without `Accept-Encoding: gzip`, checking that the stored body is the origin's gzip bytes and that both representations come back intact.
- `load/run_row.py`: one 1,000,000 object row with a single broad purge and 120,000 refetches, to measure cleanup. See `load/README.md`. It has no small shape; a run takes 20 to 45 minutes.
- `storage-loss/cache_cut_controller.py`: a small cache and origin controller that prepares and recovers a Hogan store around a storage cut. `run_upgrade_rollback.py` also uses it.

Other drivers and helpers:

- `run_upgrade_rollback.py`: upgrades a store from one Hogan build to the next, interrupts a handoff, and rolls back to a safe empty store. It loads `storage-loss/cache_cut_controller.py` from `/storage-loss`.
- `ledger.py` and `payload.py`: the external reference ledger and the deterministic gzip bodies used by the 3M drivers, the canary and the gzip probe.
- `origin.py`: the base classes every test origin uses (see below).
- `audit_failed_3m.py`: re-audits the stopped store of a failed 3M row.
- `probe_cleanup_reads.cc` and `check_cleanup_probe.py`: a read-only RocksDB probe of cleanup read cost, and the check of its output.
- `run-pressure.sh` and `run-safe-empty.sh`: run the pressure and safe-empty VTCs inside a container that already has the Hogan tree at `/hogan`.
- `storage-loss/`: the storage-loss experiment with Linux `dm-log-writes`. Its own `README.md` describes the image. `v2/` is the second, root-frozen run of the same tools.

## Running the unprivileged tools

These launch scripts take every path from the environment and stop with a message if a variable is unset:

- `run_canary_rehearsal.sh` and `run_canary_main.sh`
- `run_cache512_rehearsal.sh` and `run_cache512_main.sh`
- `run_upgrade_rollback.sh` and `run_upgrade_rollback_v2.sh`
- `launch-and-record.sh`, which runs one of the above and records its log, start and end times, script hash and exit code

The variables:

- `HOGAN_TREE`: the built Hogan tree, mounted read-only at `/hogan`.
- `HOGAN_OLD_TREE`: the previous built Hogan tree, mounted read-only at `/old` (upgrade and rollback only).
- `HOGAN_QUALIFICATION`: this directory, mounted read-only at `/qualification`. Its `storage-loss` subdirectory is mounted at `/storage-loss` for the upgrade and rollback run.
- `HOGAN_EVIDENCE`: a directory holding the source manifest `r5-source.sha256`, mounted read-only at `/evidence`. `launch-and-record.sh` writes its job records here, so it must be writable on the host.
- `HOGAN_DATA`: a writable directory, mounted at `/data`. Each driver writes its output and Hogan database under a fixed name there and refuses to start if that name already exists, so use a fresh directory for each run.
- `HOGAN_IMAGE`: the image ID. The campaign used `sha256:afa7fd5a723258e786f11c5b4905a7805080f8c8eb575f30ee06bcc98518b044`.
- `HOGAN_CONTAINER`: the container name.

Give paths without a trailing slash; `launch-and-record.sh` only accepts scripts directly under `HOGAN_QUALIFICATION` or its `storage-loss` directory. Run one container at a time. For example:

```sh
export HOGAN_TREE=/srv/hogan-r5 HOGAN_QUALIFICATION=/srv/qualification \
  HOGAN_EVIDENCE=/srv/evidence HOGAN_DATA=/data/canary-check \
  HOGAN_IMAGE=sha256:afa7fd5a723258e786f11c5b4905a7805080f8c8eb575f30ee06bcc98518b044 \
  HOGAN_CONTAINER=hogan-canary-rehearsal
nohup sh "$HOGAN_QUALIFICATION/launch-and-record.sh" canary-rehearsal \
  "$HOGAN_QUALIFICATION/run_canary_rehearsal.sh" > /srv/evidence/canary-rehearsal.launcher.log 2>&1 &
```

The rehearsals took under a minute each on the campaign server; their launch scripts allow four. The canary takes up to 20 minutes and the 512 MiB 3M row up to two and a half hours.

`run_3m.py` and `run_3m_observed.py` have no launch script. Run them with the same container shape as `run_cache512_rehearsal.sh`, changing only the script name and `--out`. `gzip_probe.py` has none either; the campaign did not record its command. A shape that works:

```sh
sudo -n docker run --rm --name hogan-gzip-probe --network none --ulimit nofile=524288:524288 \
 --memory 12g --memory-swap 12g --cpus 8 --tmpfs /instance:exec,size=512m \
 -v "$HOGAN_TREE:/hogan:ro" -v "$HOGAN_QUALIFICATION:/qualification:ro" -v "$HOGAN_DATA:/data" \
 "$HOGAN_IMAGE" timeout 300 python3 /qualification/gzip_probe.py --out /data/gzip-handoff \
 --prefix /hogan/.work/vinyl-prefix --lib-dir /hogan/.work/hogan-production \
 --verifier /hogan/tools/hogan_cleanup_verify.py --instance /instance
```

`load/run_row.py` is run with `load/` mounted on its own at `/runner`, as `load/README.md` shows. The source manifest that command names, `final-inputs.sha256`, was kept only in the campaign's directory on the server and is not in this repository.

## Tools that cannot run as they stand

These are pinned to the 8 December campaign and still name its directories, row outputs, hashes or devices:

- `run_cleanup_probe.sh` and `run_failed_3m_audit.sh`: they read the stopped database of the campaign's failed 3M row and check pinned hashes of the probe.
- `run-r5-rest.sh`: runs the Hogan test scripts from the campaign's `r5` tree and writes into its evidence directory.
- `storage-loss/run_guard_checks.sh`, `run_app_dry_plan.sh` and `run_protocol_smoke.sh`: they need the derived storage-model image `sha256:a76b135931d12b96d05bf847452b953720328acfd765820c5e262995b835df8f`, built from `Dockerfile.replay` and removed after the campaign.
- `storage-loss/run_privileged_raw.sh`, `run_privileged_apps.sh`, `run_authorized_device_job.sh` and their `v2/` copies: they need `--privileged`, the `dm_log_writes` kernel module, loop and device-mapper devices, a root-frozen copy of the tools under `/run`, and the owner's written approval. They also pin the hash of an approved plan, and that plan records the hash of `cache_cut_controller.py`, which has since changed.

## The test origin

Every test origin subclasses the classes in `origin.py`, which set three things:

- TCP_NODELAY on each accepted connection;
- a 64 KiB write buffer, so the headers and body of a response leave in one send when the handler returns;
- a listen backlog of 1024.

Without the first two, the origin sent headers and body separately with Nagle's algorithm on. On a reused loopback connection the body then waited about 40 ms for Vinyl's delayed ACK of the headers, and the canary reported that wait as refill latency. Without the third, Python's default backlog of 5 overflowed when Vinyl opened 64 backend connections at once, and some first requests took 1 to 3 s while dropped SYNs were retried. The measurements are in the workspace record `investigations/20261208-hogan-origin-refill-delay/report.md`. Results from the 8 December campaign were taken with the old origin, so their refill latencies include this delay.

`load/run_row.py` and `storage-loss/cache_cut_controller.py` (and its `v2/` copy) set the same three attributes inline, because their launch commands mount them without this directory and so they cannot import `origin.py`. Keep the copies in step with `origin.py`.

The 3M drivers, the canary and the gzip probe record the hash of `origin.py` with their other inputs. No script in this directory makes the custody copies of a canary run's inputs that the campaign kept with its results; when making them, include `origin.py`.
