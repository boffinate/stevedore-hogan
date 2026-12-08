# Production-readiness contract

This release path prioritises freshness and reliable recovery at about 1,000 reads/s. The named single-store benchmark profile below passed the roadmap’s component gates, including independent Astra review. General experimental/default status outside that profile is unchanged; an actual application rollout needs its own deployment acceptance. The 8 December 2026 owner decision retains 15 ms attributed latency as an aspiration; exceeding it does not block this reliability release. Keep reporting attributed latency and HTTP latency separately. No additional maximum-throughput campaign follows from this decision.

## Freshness boundary

A successfully acknowledged matching tag purge makes older covered bytes unservable at any final freshness decision after acknowledgement. A decision before acknowledgement may finish transmitting afterward. Socket first-byte and client-receipt time do not define this contract. Every cached path must call `hogan.stale()` in hit and final delivery, including grace, origin errors, busy waiters, resident objects, restored stubs and 304 replacement. Reserve with `hogan.begin_fetch()` before origin access and preserve the configured origin tag header. Do not swallow hook failures or report unsuccessful invalidations as success.

An origin change without an invalidation remains undiscoverable. The caller must durably retain delivery intent with the origin mutation and reconcile each serving target until it acknowledges or is removed from service. Duplicate delivery is safe. Origin-commit-time atomic cutover needs additional coordination and is outside this acknowledgement contract.

## Failure and admission

A RocksDB purge write error may have committed. Publish an uncertainty fence before returning failure. The fence must cover held final-delivery requests, memoized verdicts, new reservations and reusable publication. Keep failed intent for authoritative reconciliation. Removing a routing target alone does not protect a request already selected for delivery or a caller reaching the cache directly.

A locally healthy history table is insufficient startup evidence. Use the qualified readiness mode, keep the new child out of cache service, and replay the complete history needed to protect retained bytes or rebuild an empty store. A watermark covering only recent missed messages does not establish safety after corruption of an older generation. Fence concurrent origin changes across the replay/readiness handoff; a mutation must either precede and join replay or follow and use normal acknowledged fan-out. A trusted controller's readiness assertion attests that external protocol; it does not discover pending intent automatically. An ambiguous running store cannot clear its fence with a readiness assertion.

Bypass must reach an authoritative origin, with no stale intermediary or lagging replica. If the origin is unavailable, fail explicitly. Authenticate purge and readiness control independently of ordinary client traffic. Never expose a client header that certifies readiness or bypasses freshness checks.

## First deployment profile

Qualify one persistent Hogan store per process, `sst_index=fixed`, and a pinned Hogan/VMOD/Vinyl/RocksDB/VCL tuple. Run deployment profiles one at a time, as requested by the owner. Record effective `sync=`, `objects=`, `disk=`, history, block cache and memtable settings, tag/header limits, filesystem/device/barrier assumptions, RAM budget and disk reserve before each profile starts. Previous laboratory RSS limits are stops, not sizing promises.

The qualified remote-lab profile is one store with required readiness, `sst_index=fixed`, a 512 MiB resident budget, a 512 MiB block cache, `memtable=16M`, `sync=1`, `objects=3600000` and `disk=64G`. It uses about 10 KiB gzip bodies produced from 80 KiB raw origin bodies, BlobDB value compression disabled, the benchmark server's Samsung NVMe/ext4, and an 8 GiB cache-process RSS limit. The completed 3M cache-512 run reached 2.88 GB peak RSS, 36.77 GB (34.25 GiB) allocated disk before the controlled stop, 2.635 GB quiet disk usage and a 79.341 s loader interval. The tested recommendation is `disk=64G`; this does not establish the exact minimum. The earlier 32 GiB guess is below the observed allocation, and that setting limits the live target to about 16 GiB. Those measurements bound this named laboratory profile; they do not size a production deployment or establish another device's capacity.

The owner selected the benchmark server’s Samsung NVMe/ext4 for the first storage qualification. Durable caller delivery and reconciliation with origin mutations remain caller responsibilities; Hogan supplies the acknowledgement and readiness boundary, not the caller's delivery system. The lab replay controller demonstrates that interface contract rather than qualifying an application. Do not present a laboratory profile as an accepted production configuration. Multi-node service additionally requires durable fan-out and per-child reconciliation before a returning node reuses old bytes.

## Recovery and operations

Alert on uncertainty/unreadiness, purge failures/refusals and outbox lag, floor raises, persistence errors, restore failure, disk reserve/admission stops, and cleanup coverage/errors. Distinguish invalidated primaries, orphan memberships and physical garbage. Zero save-queue depth does not establish index convergence. Sweep counts alone do not establish coverage.

On uncertainty, remove cached service, retain all pending intent, and use authoritative bypass or explicit failure. Reopen only behind readiness, then perform full authoritative replay with a fenced handoff or a verified empty rebuild. Record the child incarnation, replay witness and transition. Reconciliation must be bounded and exercised against the caller’s delivery mechanism; an indefinitely fenced outage is not availability acceptance.

For format changes, interrupted upgrades or rollback, preserve acknowledged invalidations or start empty and refill authoritatively. Never serve a snapshot predating a purge without replay. Rehearse cold-origin load and disk reserve before rollout. Process-crash evidence does not prove power-loss durability; qualify storage-loss semantics on a disposable device or VM, never by power-cycling the shared benchmark server.

Canary service follows technical gates, with frozen duration/traffic scope, version witnesses through the actual authenticated purge route, node-removal and authoritative-bypass checks, and rollback evidence. A wrong version or missing acknowledgement removes the affected target. The owner accepts any actual deployment and rollout; Astra independently reviews the component source and raw evidence.

## Qualification evidence

The execution record lives in the workspace investigation `investigations/20261208-hogan-production-readiness/`. The harness that produced it lives in `qualification/` in this repository, imported as run in commit 0e39b7b and since changed; `qualification/README.md` says what each tool does and which ones are pinned to that campaign. Record each source manifest, image/build identity, attempted command, raw trace, exit and failure disposition. Preserve the previous historical 3M failure and unfinished broad-purge sweeps. New code requires a new measured cohort; accepted old results support only unchanged claims.

Completed remote evidence covers the full R5 suites (95 production, 137 debug and 137 ASan tests), 11 mutation checks, 3M cache-512 qualification, and the R4-to-R5 upgrade plus R4 safe-empty rollback rehearsal. The owner-authorised storage model also passed raw controls and both acknowledged-purge/EIO ext4 replay cases, with independent byte-for-byte sector reconstruction and recovered history/body review. Physical SSD power-loss behaviour remains an explicit assumption, outside this software write-loss model. The bounded benchmark canary also passed independent review: all 603,001 successful responses, the planned explicit origin503, nine purge acknowledgements, quarantine/rejoin and the exact final audit reconciled. The 3,000 final valid objects had exactly 10,500 memberships per direction, with no orphans or errors. The full canary supplied 600 seconds of active traffic at 1,000 reads/s on 3,000 keys; the separate 3M run supplies capacity evidence, and the separate R4 fresh-store rehearsal supplies rollback evidence. No further component test is required. Benchmark qualification does not authorize a production deployment. HTTP p99 was 0.810 ms for 588,000 cache hits and 43.049 ms for 12,000 origin refills. All 10,160 responses above 15 ms were refills; maximum cache-hit HTTP latency was 14.602 ms. Nine purge acknowledgements took 5.52–5.94 ms. These are HTTP measurements, not attributed Hogan latency, and the owner’s 15 ms aspiration remains nonblocking. A later experiment attributed the roughly 41 ms refill time to the canary’s Python test origin, not to Hogan or Vinyl: it sent headers and body as two sends with Nagle’s algorithm on, so the body waited for Vinyl’s delayed ACK of the headers. One full canary with that origin fixed, on a modified copy of the driver and without independent review, had refill p99 1.512 ms over 12,000 refills, cache-hit p99 0.818 ms and three of 600,000 paced responses above 15 ms (maximum 20.751 ms); Vinyl’s own timestamps put about 20 ms of the two slowest after its response had finished. Record: `investigations/20261208-hogan-origin-refill-delay/report.md`.

## Controller handoff for required readiness

Configure `readiness=required` with `tags=`. Each child receives a new 128-bit incarnation and begins with `g_tag_startup_unready=1`. `hogan.ready(store)` reports local service readiness. Purges remain admitted while startup quarantine is active so the controller can replay; reservations, reusable publication and cached delivery remain fenced. Restoration's history checks do not treat quarantine as an invalidation of every saved object.

The trusted controller loads a read-only VCL whose `vcl_init` logs `hogan.incarnation(store)` to the privileged VSL channel. It captures that literal, completes authoritative replay or an empty rebuild under the application's mutation barrier, then loads a separate control VCL calling `hogan.reconcile(store, "captured-literal")` in `vcl_init`. Both control functions are restricted to initialisation. Keep stale-token refusal harmless so a returning child remains administrable and unready. Check readiness and the same child incarnation before adding service.

Never deploy `reconcile(store, incarnation(store))` in a retained VCL: Vinyl reruns VCL initialisation for every new child, which would certify a replacement automatically. A retained literal assertion cannot match the next child. `reconcile` cannot clear uncertainty from an ambiguous write; remove service and perform the restart/full-replay or rebuild procedure first. Loading a control VCL is a privileged operator action, and the controller must also preserve/select the independently reviewed serving VCL.

The repository's regression control endpoints are test fixtures, not an authenticated production purge API. Production authentication, caller delivery custody, replay-barrier implementation and authoritative bypass still require deployment evidence.

## Serving configuration and operational signals

Keep the authenticated replay endpoint reachable while ordinary cache traffic is quarantined. Handle that control route before the receive-time readiness guard. A controller that removes the purge endpoint along with data traffic cannot catch a node up. Restrict CLI/VCL-load access independently of HTTP purge authentication.

Call `hogan.ready(store)` at the final decision for every cache-derived response that could have moved outside Hogan, as well as `hogan.stale()` for the selected object. A receive-only guard cannot cover held deliveries. `stale()` normally returns false outside Hogan, so it cannot identify an earlier Hogan dependency by itself. The tested diagnostic VCL restarts a final decision that sees unreadiness, and its receive guard then returns 503. An external authoritative bypass needs its own tested routing and origin-error policy.

Use per-child identity when reading counters: a reset after restart does not certify recovery. Before admitting service, require the reviewed serving VCL/configuration hash, the current child's local ready state, and the external replay or empty-rebuild witness. Loading a control VCL successfully is insufficient because a stale literal assertion may return false harmlessly. Verify readiness for the same incarnation afterward; discard obsolete inactive control VCLs to bound their retention.

Operational responses are tied to the invariant being protected:

- `g_tag_uncertain > 0`, or `ready()` false on a target receiving cache traffic: remove cached service immediately, retain intent and use authoritative bypass or explicit failure. Reopening alone does not reconcile intent.
- Any increase in `c_tag_purge_fail` or `c_tag_purge_refused`: publication remains incomplete for that target. Retain and replay the intent; never convert the HTTP failure into an acknowledgement. Distinguish known refusal from ambiguous persistence.
- Any increase in `c_persist_fail`, `c_write_fail`, or a sustained `g_write_failing`: investigate as a storage or persistence failure. A persistence-loss counter is not a successful capacity refusal. Preserve the fault trace and stop qualification on an unexpected increase.
- Changes in `g_tag_history_floor`, and mismatches between externally witnessed history and `g_tag_history_high`: account for conservative invalidation and origin refill; unexplained loss or missing required history blocks readiness. Floor/high gauges alone cannot detect a missing nonmaximum generation.
- `g_tag_cleanup_requested > g_tag_cleanup_covered`, nonzero queue/in-flight work, or an active pass: track progress against the declared operating bound. Increasing `c_tag_cleanup_error` requires diagnosis. Zero/equal independently read gauges need producer quiescence and a completed initial sweep before an exact audit can establish coverage.
- Directory use plus `g_disk_reserve` approaching `disk=`, filesystem availability below the qualified reserve, or admission-stop counters: stop adding pressure and remove/bypass an unhealthy target before exhausting history/recovery space. Observe physical bytes separately from invalidated primaries and orphan rows. Do not use forced compaction as the normal recovery proof.
- Restore completion or failure: reconcile `c_restored`, `c_restore_skip` and expected inventory with actual current-version/origin witnesses. A zero restored count at boot is not completion; wait for positive inventory/skip accounting or the explicit restore log. Full object restoration need not block serving when the tested history/replay handoff already establishes safety.

`c_restore_skip` classifies records that were not restored. It does not prove that their primary deletions committed. A controller using restoration completion as its readiness policy must also require zero persistence failures, successful scan completion and the expected inventory. A failed loader deletion can have committed despite its error; withhold reconciliation, retain quarantine and recover on a healthy reopened or empty store. Cleanup coverage remains unavailable after an aborted scan.

## Recovery fault verification

Run verification from the remote Docker checkout. The ordinary production/debug/ASan suites cover the interspersed restore-deletion fixture and interrupted restoration. The focused positive fixture also reads the stopped WAL to require one 256-ID group plus its 44-ID tail, then compares the entire primary/index state with its external HTTP ledger.

The dedicated sync-fault mode builds a test-only preload library inside the same Docker image and runs its selected fixtures sequentially:

```sh
HOGAN_DEBUG=0 HOGAN_WAL_FAULTS=1 scripts/docker-test.sh
HOGAN_DEBUG=1 HOGAN_WAL_FAULTS=1 scripts/docker-test.sh
HOGAN_DEBUG=1 HOGAN_ASAN=1 HOGAN_WAL_FAULTS=1 scripts/docker-test.sh
```

The helper returns one `EIO` from `fsync` or `fdatasync` only for a WAL descriptor inside the fixture's named database directory. A fired witness must accompany the expected error. The production fixture exercises failed purge fencing, a held verdict, restart quarantine and replay. Debug and ASan additionally fail a loader's final deletion batch and require no successful deletion or cleanup claim for that failed result. Unconfigured ordinary suites skip these external fault fixtures explicitly. These tests exercise RocksDB's POSIX error handling; they do not establish hardware power-loss durability.

The 600-second cleanup drain and memory/disk stops in the laboratory plan are experiment bounds. The eventual production alert timings and reserves belong to the named qualified profile; they are not invented customer purge-frequency requirements.
