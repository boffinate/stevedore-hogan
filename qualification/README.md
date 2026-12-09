# Qualification harness

These tools qualified Hogan for production on 8 December 2026. Commit 0e39b7b holds them exactly as they ran in that campaign, including the drivers and scripts that have since been merged or removed.

Everything here runs inside Docker on the benchmark server, never on a workstation. The drivers expect the built Hogan tree (with `.work/vinyl-prefix`, `.work/hogan-production`, `.work/rocksdb` and `tools/hogan_cleanup_verify.py`) to be mounted read-only at `/hogan`, and this directory at `/qualification`.

Build the tree with the repository's own scripts: `HOGAN_DEBUG=0 scripts/docker-test.sh` builds Vinyl into `.work/vinyl-prefix` and Hogan into `.work/hogan-production`. The tree carries its own RocksDB. `libhogan.so` has it linked in, and `scripts/build-rocksdb.sh` keeps a shared copy of the same build for the verifier under `.work/rocksdb/`, where the file `current` names the directory in use. The verifier loads only the library named in `HOGAN_ROCKSDB_LIB`. The launch scripts here read `current` and pass that variable to the container, so they stop if the tree was not built this way.

Run the drivers in the build image, the one `scripts/docker-image.sh` names: `hogan-build:` followed by the first 12 digits of the SHA-256 of `docker/build.Dockerfile`. The test scripts build it when it is missing. No RocksDB needs to be installed in the image; a current `libhogan.so` takes only `libsnappy`, the C++ runtime and libc from it. `run_upgrade_rollback.sh` is the exception, described below.

## What each tool is for

Drivers with a test origin:

- `run_3m.py`: the 3 million object tagged qualification row. It fills the store, runs paced read waves with half and broad tag purges, kills and restarts the cache, checks every response against an external SQLite ledger, and finishes with an independent audit of the stopped store. `--rehearsal` runs the same steps with 3,000 keys. `--blockcache-mib 16` or `--blockcache-mib 512` sets the RocksDB block cache. One of `--observe-disk` and `--no-observe-disk` is required. `--observe-disk` adds allocated database bytes by file class, free filesystem space, host memory and cache I/O to every sample, takes extra samples at the start of the fill and of the recovery reads, and records open-but-unlinked database bytes and free space before the kill. It also changes the physical recovery check: instead of passing on the first sample where allocated bytes fit within the live charge plus reserve, it needs two consecutive samples where allocated plus open-but-unlinked bytes fit and RocksDB reports no flush or compaction. Each recovery observation before the passing one goes to `physical-recovery-samples.jsonl`; the passing one goes to `physical-recovery.json`.
- `run_canary.py`: a bounded canary with production-like traffic over 3,000 keys, five paced epochs, a planned origin outage and a planned child kill and restart. It is not a 3M sizing row. It subclasses the controller in `run_3m.py` and always runs with `--observe-disk` behaviour. `--rehearsal` shortens each epoch to 1,200 reads.
- `gzip_probe.py`: eight keys requested with and without `Accept-Encoding: gzip`, checking that the stored body is the origin's gzip bytes and that both representations come back intact.
- `load/run_row.py`: one 1,000,000 object row with a single broad purge and 120,000 refetches, to measure how the purge and the refetches drain and to audit the stopped store. See `load/README.md`. It has no small shape; a run takes 20 to 45 minutes.
- `storage-loss/cache_cut_controller.py`: a small cache and origin controller that prepares and recovers a Hogan store around a storage cut. `run_upgrade_rollback.py` also uses it.

Other drivers and helpers:

- `run_upgrade_rollback.py`: upgrades a store from one Hogan build to the next, interrupts a handoff, and rolls back to a safe empty store. It checks the old and new `libhogan.so`, the VMOD and `vinyld` against the hashes in its `FROZEN` table, which are those of the campaign's r4 and r5 builds, so it runs only against those two builds. Both load Ubuntu's `librocksdb`, and so does the verifier in the r5 tree, so this driver needs an image with Ubuntu's `librocksdb` 9.11.2-1, such as the campaign's, and it audits with that library. `run_upgrade_rollback.sh` does not pass `HOGAN_ROCKSDB_LIB`. Qualifying another pair of builds needs their hashes in that table.
- `ledger.py` and `payload.py`: the external reference ledger and the deterministic gzip bodies used by the 3M driver, the canary and the gzip probe.
- `origin.py`: the base classes every test origin uses (see below).
- `run-test-suite.sh`: runs the Docker test scripts in `scripts/` against a Hogan tree (tags, generations and their ASan builds, the cleanup verifier, the generation mutants, and the WAL fault suites in production, debug and ASan builds), records each one's command, log, start time and exit code, and writes the hashes of the resulting binaries. Besides each script's exit code it requires 11 rejected mutants, the expected number of passing WAL tests in each build, and the loader's rejected-id deletion failure message in the debug and ASan WAL logs.
- `run-pressure.sh` and `run-safe-empty.sh`: run the pressure and safe-empty VTCs inside a container that already has the Hogan tree at `/hogan`. The pressure VTCs audit their stores, so `run-pressure.sh` sets `HOGAN_ROCKSDB_LIB` from `/hogan/.work/rocksdb/current`.
- `storage-loss/`: the storage-loss experiment with Linux `dm-log-writes`. Its `README.md` describes the tool image; the steps to run it are below.

## Running the unprivileged tools

These launch scripts take every path from the environment and stop with a message if a variable is unset:

- `run_3m.sh SHAPE BLOCKCACHE SAMPLING`, where `SHAPE` is `rehearsal` or `main`, `BLOCKCACHE` is `16` or `512`, and `SAMPLING` is `observe-disk` or `no-observe-disk`. It writes `/data/3m-SHAPE-cacheBLOCKCACHE-SAMPLING`.
- `run_canary.sh SHAPE`, where `SHAPE` is `rehearsal` or `main`. It runs with a 512 MiB block cache and writes `/data/canary-SHAPE`.
- `run_upgrade_rollback.sh`, which writes `/data/upgrade-rollback` and `/data/upgrade-rollback-databases`.
- `launch-and-record.sh NAME SCRIPT [ARGUMENTS...]`, which runs one of the above with the given arguments and records its log, arguments, start and end times, script hash and exit code as `NAME.*` in `HOGAN_EVIDENCE`.

These settings reproduce the drivers the campaign ran:

| Campaign driver | Equivalent |
| --- | --- |
| `run_3m.py` | `run_3m.sh SHAPE 16 no-observe-disk` |
| `run_3m_observed.py` | `run_3m.sh SHAPE 16 observe-disk` |
| `run_3m_cache512.py`, through `run_cache512_rehearsal.sh` and `run_cache512_main.sh` | `run_3m.sh rehearsal 512 observe-disk` and `run_3m.sh main 512 observe-disk` |
| `run_canary.py`, through `run_canary_rehearsal.sh` and `run_canary_main.sh` | `run_canary.sh rehearsal` and `run_canary.sh main` |
| `run_upgrade_rollback.sh` and `run_upgrade_rollback_v2.sh` | `run_upgrade_rollback.sh` |

The variables:

- `HOGAN_TREE`: the built Hogan tree, mounted read-only at `/hogan`.
- `HOGAN_OLD_TREE`: the previous built Hogan tree, mounted read-only at `/old` (upgrade and rollback only).
- `HOGAN_QUALIFICATION`: this directory, mounted read-only at `/qualification`.
- `HOGAN_EVIDENCE`: a directory holding the source manifest `r5-source.sha256`, mounted read-only at `/evidence`. `launch-and-record.sh` writes its job records here, so it must be writable on the host.
- `HOGAN_DATA`: a writable directory, mounted at `/data`. Each driver refuses to start if its output name already exists, so use a fresh directory for each run.
- `HOGAN_IMAGE`: the full ID of the build image that `scripts/docker-image.sh` names, from `docker image inspect --format '{{.Id}}'`. The campaign used `sha256:afa7fd5a723258e786f11c5b4905a7805080f8c8eb575f30ee06bcc98518b044`, which has Ubuntu's `librocksdb` installed; `run_upgrade_rollback.sh` still needs that image.
- `HOGAN_CONTAINER`: the container name.

Give paths without a trailing slash; `launch-and-record.sh` only accepts scripts directly under `HOGAN_QUALIFICATION` or its `storage-loss` directory. Run one container at a time. For example:

```sh
export HOGAN_TREE=/srv/hogan HOGAN_QUALIFICATION=/srv/qualification \
  HOGAN_EVIDENCE=/srv/evidence HOGAN_DATA=/data/canary-check \
  HOGAN_IMAGE=sha256:BUILD_IMAGE_ID \
  HOGAN_CONTAINER=hogan-canary-rehearsal
nohup sh "$HOGAN_QUALIFICATION/launch-and-record.sh" canary-rehearsal \
  "$HOGAN_QUALIFICATION/run_canary.sh" rehearsal > /srv/evidence/canary-rehearsal.launcher.log 2>&1 &
```

The rehearsals took under a minute each on the campaign server; their launch scripts allow four. The canary takes up to 20 minutes and a 3M main row up to two and a half hours.

`gzip_probe.py` has no launch script; the campaign did not record its command. A shape that works:

```sh
rocksdb=$(cat "$HOGAN_TREE/.work/rocksdb/current")
sudo -n docker run --rm --name hogan-gzip-probe --network none --ulimit nofile=524288:524288 \
 --memory 12g --memory-swap 12g --cpus 8 --tmpfs /instance:exec,size=512m \
 -e HOGAN_ROCKSDB_LIB="/hogan/.work/rocksdb/$rocksdb/tools/librocksdb.so" \
 -v "$HOGAN_TREE:/hogan:ro" -v "$HOGAN_QUALIFICATION:/qualification:ro" -v "$HOGAN_DATA:/data" \
 "$HOGAN_IMAGE" timeout 300 python3 /qualification/gzip_probe.py --out /data/gzip-handoff \
 --prefix /hogan/.work/vinyl-prefix --lib-dir /hogan/.work/hogan-production \
 --verifier /hogan/tools/hogan_cleanup_verify.py --instance /instance
```

`load/run_row.py` is run with `load/` mounted on its own at `/runner`, as `load/README.md` shows. The source manifest that command names, `final-inputs.sha256`, was kept only in the campaign's directory on the server and is not in this repository.

`run-test-suite.sh` runs on the host, not in a container, because the scripts it calls start their own containers. It needs `HOGAN_TREE`, which here must be writable because the scripts build into it, `HOGAN_EVIDENCE`, where it writes `test-CASE.command`, `.started`, `.log` and `.exit` for each case and `test-suite-binaries.sha256` at the end, and `HOGAN_IMAGE`, the build image the scripts run. It stops if that image is missing, because the scripts would otherwise build a new one.

## The storage-loss experiment

The unprivileged storage-loss tools take their paths from `HOGAN_STORAGE_*` variables. The privileged run takes nothing from the environment or the command line except the phase: it uses two fixed locations under `/run`, which is root-owned and cleared at every boot, and reads everything else from the owner's record.

- `/run/hogan-storage-frozen`: the root-owned copy of the tools that the privileged run executes.
- `/run/hogan-storage-authorization`: the owner's record, the operator's approval, the raw receipt, and the log and exit files of each privileged phase.

The steps, in order:

1. Build the derived tool image from `storage-loss/Dockerfile.replay` as `storage-loss/README.md` describes, and set `HOGAN_STORAGE_IMAGE` to its full ID. Set `HOGAN_STORAGE_TREE` to the built Hogan tree.
2. Run `storage-loss/runtime-libraries.sh` in the base and the derived image with the tree mounted at `/hogan`, check that the outputs are identical, and set `HOGAN_STORAGE_RUNTIME` to that file and `HOGAN_STORAGE_RUNTIME_SHA256` to its reviewed SHA-256.
3. `storage-loss/run_guard_checks.sh` (also needs `HOGAN_QUALIFICATION`, `HOGAN_EVIDENCE` and `HOGAN_DATA`) runs the parser and custody unit tests, the drivers' `--help`, and four refusal checks: the raw arm, the raw receipt wrapper and the application cuts without approval, and the owner check run from outside the frozen copy. It passes when `$HOGAN_DATA/storage-guard-checks/result.txt` reads `all unprivileged guards passed`.
4. `storage-loss/run_protocol_smoke.sh` (also needs `HOGAN_QUALIFICATION` and `HOGAN_DATA`) exercises both controller protocols without a storage model and writes `$HOGAN_DATA/storage-protocol-smoke`.
5. `storage-loss/test_privileged_refusals.py` checks that the privileged wrapper refuses before calling `docker` on every input the owner did not approve. It replaces `/usr/bin/docker` with a stub and builds the fixed `/run` layout, so it refuses to run anywhere but as root in a throwaway container with no `dm_log_writes` module. From the repository root:

   ```sh
   docker run --rm --network none -v "$PWD/qualification/storage-loss:/src:ro" \
     python:3.12-slim python3 /src/test_privileged_refusals.py -v
   ```

6. As root, `sudo -n /usr/bin/python3 -I storage-loss/prepare_device_baseline.py --raw DIR` creates `/run/hogan-storage-authorization` and the empty raw directory `DIR`, and records the host's kernel, boot, module state and device-mapper and loop state in `device-baseline.json` there. `DIR` must be absolute and canonical, and its parent and every ancestor must be root-owned and writable only by root.
7. `storage-loss/run_app_dry_plan.sh` (also needs `HOGAN_QUALIFICATION`, `HOGAN_EVIDENCE`, `HOGAN_STORAGE_RUNTIME`, `HOGAN_STORAGE_RUNTIME_SHA256`, and new paths in `HOGAN_STORAGE_INPUTS` and `HOGAN_STORAGE_APP`) copies the runtime comparison into the inputs directory and checks its hash, writes `plan.json` into the application directory, makes the application directory and the plan root-owned, and writes the plan's digest and the directory identities to `storage-app.plan-sha256` and `storage-app.identities` in `HOGAN_EVIDENCE`. The plan records the image, boot, kernel, the hashes of every tool and binary the cuts use, and the geometry. Choose `HOGAN_STORAGE_APP` under a parent that, with every ancestor, is root-owned and writable only by root. Besides `docker`, this script uses `sudo` for `mkdir`, `chown`, `chmod`, `sha256sum` and `stat` on the application directory.
8. As root, freeze everything the privileged run uses, so that nobody but root can change it between approval and use:
   - Create `/run/hogan-storage-frozen` and copy into it the files of `storage-loss/` from the commit the owner reviewed, with no links. Every file and directory in it must be root-owned and writable only by root. The plan records the hashes of `run_cache_cuts.py`, `run_capability.py` and `cache_cut_controller.py`, so those must be byte-identical to what the dry plan read. The other files, including the owner check and the wrapper, are not in the plan: compare them with the reviewed commit, because the check can confirm their ownership and modes but not that the right bytes were copied.
   - Copy the Hogan tree and the inputs directory to new directories, for example with `cp -a` followed by `chown -R root:root` and `chmod -R go-w`. Their contents must be identical to what the dry plan read, since the run regenerates the plan and compares it. Their parents and every ancestor must be root-owned and writable only by root, and links inside them must stay inside them.
9. The owner reviews the plan and its digest. The operator records the decision as `/run/hogan-storage-authorization/owner-authorization.json`: a regular, root-owned file with one link that only root can write, holding `approved` (`true`), `scope` (`raw capability and two conditional file-backed Hogan cuts`), `user_reply` (the owner's words), `operator`, `image`, `plan_sha256`, `boot`, `kernel`, and `directories`, which maps each of `raw`, `app`, `tree` and `inputs` to an object with `path`, `device` and `inode`. The raw entry comes from `device-baseline.json`, the app entry from `storage-app.identities`, and the tree and inputs entries are the frozen copies from step 8. Each path must be absolute and canonical and use only letters, digits, `.`, `_`, `/` and `-`, and no two may overlap.
10. Load `dm_log_writes`, then start the raw capability arm as root by the wrapper's fixed absolute path, exactly as here. The wrapper refuses to run from any other path.

    ```sh
    sudo -n /bin/sh /run/hogan-storage-frozen/run_authorized_device_job.sh raw
    ```

    It writes `storage-raw.log`, `storage-raw.exit` and the receipt `raw-capability.json` in the authorization directory.
11. The operator writes `/run/hogan-storage-authorization/approval.json`, root-owned with one link and writable only by root, with `approved` (`true`), `operator`, `plan_sha256`, `raw_receipt_sha256` (the SHA-256 of `raw-capability.json`) and `scope` (`two named file-backed Hogan cuts on this frozen plan`).
12. Run the two application cuts the same way with `apps` in place of `raw`. It needs `storage-raw.exit` to read `0`.
13. Copy the authorization directory and the raw and application directories somewhere durable before the next reboot; `/run` does not survive one.

`run_authorized_device_job.sh` resets `PATH`, refuses unless it runs as root from its fixed path, and calls every host command by absolute path. It runs `check_owner_permission.py` first, in a clean environment. The check refuses unless:

- `/run/hogan-storage-frozen` and `/run/hogan-storage-authorization`, and every ancestor of each, are root-owned directories that only root can write;
- every entry in the frozen copy is a root-owned directory or regular file that only root can write;
- the owner's record is a root-owned regular file with one link that only root can write, and is a JSON object with no repeated keys;
- each directory the record names exists at that canonical path, has the recorded device and inode, and is root-owned and writable only by root along with every ancestor;
- every entry in the tree and inputs directories is root-owned and writable only by root, and every link there stays inside its directory;
- the record approves the scope, names a user reply and an operator, and matches the SHA-256 of the root-protected `plan.json`, the current boot ID and kernel release, and a well-formed image ID;
- for the application cuts, `storage-raw.exit` reads `0`, the raw model directory is protected, and `approval.json` is a root-protected JSON object with no repeated keys that gives `approved` as `true`, the scope, an operator, the SHA-256 of `plan.json` and the SHA-256 of the root-protected `raw-capability.json`.

Only then does it create the phase's log and exit files, exclusively and without following links, and print the approved values on one line. The wrapper opens the log and exit files at once and writes only through those open files, so nothing a container does to the names afterwards changes where the host writes. It then checks the form of the values and that the local image has the approved ID before it starts the privileged container. Inside the container, `run_raw_with_receipt.py` requires the `run_capability.py` it pins by hash, and `run_cache_cuts.py execute` regenerates the plan and requires it to equal the approved one, and requires `approval.json` to name the same plan and the raw receipt. A new approval is needed after every reboot, and for any change to the image, the kernel, the Hogan and Vinyl binaries, the runtime libraries, or the files the plan hashes.

These checks hold only if the frozen copy was made by root from the reviewed commit, and if the operator starts the wrapper with `sudo` and `/bin/sh` by absolute path, as above; `sudo`'s own policy decides which `sudo` and environment that is. Root can still change anything after the check.

What the checks are for: stopping a privileged run that the owner has not approved for this boot, image, plan and software, including one started by mistake or from a changed checkout. They are not a defence against a hostile local account, and are not meant to be.

Nothing here has run a privileged container since the wrapper and check were rewritten: `test_privileged_refusals.py` stops at the missing `dm_log_writes` module. The first real run should be treated as a rehearsal of the procedure itself.

## The test origin

Every test origin subclasses the classes in `origin.py`, which set three things:

- TCP_NODELAY on each accepted connection;
- a 64 KiB write buffer, so the headers and body of a response leave in one send when the handler returns;
- a listen backlog of 1024.

Without the first two, the origin sent headers and body separately with Nagle's algorithm on. On a reused loopback connection the body then waited about 40 ms for Vinyl's delayed ACK of the headers, and the canary reported that wait as refill latency. Without the third, Python's default backlog of 5 overflowed when Vinyl opened 64 backend connections at once, and some first requests took 1 to 3 s while dropped SYNs were retried. The measurements are in the workspace record `investigations/20261208-hogan-origin-refill-delay/report.md`. Results from the 8 December campaign were taken with the old origin, so their refill latencies include this delay.

Two files set the same three attributes inline. `load/run_row.py` is mounted on its own at `/runner`. `storage-loss/cache_cut_controller.py` is mounted with only the rest of `storage-loss/` at `/proposal` in the storage-loss containers, and the dry plan records its hash, so an import of `origin.py` would put code outside the approved plan. Keep both copies in step with `origin.py`.

The 3M driver, the canary and the gzip probe record the hash of `origin.py` with their other inputs. No script in this directory makes the custody copies of a canary run's inputs that the campaign kept with its results; when making them, include `origin.py`.
