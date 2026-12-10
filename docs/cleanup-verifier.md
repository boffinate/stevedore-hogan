# Checking a stopped database

Use `tools/hogan_cleanup_verify.py` to check whether a stopped Hogan database contains the objects and purge history you expect. It can distinguish objects invalidated by a purge from objects whose records have actually been deleted. Use it for recovery tests and investigations; normal cache operation does not require it.

The tool compares a format-5 database with an independent *ledger*: newline-delimited JSON describing expected objects, body hashes, tags and purge generations. Building that ledger by listing whatever survives in the database cannot reveal a completely lost object, so the controller must record expectations independently.

## Prepare the audit

Run inside the documented Docker image on the benchmark server, with the database stopped for the entire audit or an immutable checkpoint. The tool holds the same POSIX lock as a writer, opens all five column families read-only and uses one snapshot. It does not compact the database.

The verifier uses RocksDB’s C API and independent Python record parsers, rather than Hogan’s generation implementation. Set `HOGAN_ROCKSDB_LIB` to `tools/librocksdb.so` from Hogan’s pinned RocksDB build. `.work/rocksdb/current` names the build directory. An unset or missing library stops the audit; the verifier never uses a system RocksDB.

In a container with the built tree and working directory at `/hogan`, bind the ledger to the stopped database by recording its identity:

```sh
export HOGAN_ROCKSDB_LIB="/hogan/.work/rocksdb/$(cat /hogan/.work/rocksdb/current)/tools/librocksdb.so"
python3 -I tools/hogan_cleanup_verify.py --describe /data/store.db
```

`--describe` prints the RocksDB sequence, IDENTITY, manifest and database-content fingerprints. It is not an audit or independent correctness evidence. The content fingerprint reads all database files, including WAL, SST, blob, manifest, options and identity files. Allow time for that pass and keep checkpoint hashes with the external witnesses.

## Write the ledger

The first JSON line describes the checkpoint. Later lines describe every expected retained generation and every object attempt. The controller must know the store incarnation, acknowledged purges, exact object IDs, origin versions, body hashes, tag sets and committed deletions. It must also establish that producers stopped before the checkpoint.

Example structure, with placeholder hashes to replace from the checkpoint description and independent body records:

```json
{"type":"checkpoint","store":"node-a/rebuild-42","sequence":123,"identity_sha256":"...","manifest_sha256":"...","checkpoint_sha256":"...","boundary":"covered","witness":"external-ledger-cut-17","floor":0,"high":22}
{"type":"generation","tag":"news","generation":22}
{"id":19,"state":"retained","version":"article-9/v0","body_sha256":"...","tags":["site","news","article-9"]}
{"id":23,"state":"retained","version":"article-9/v1","body_sha256":"...","tags":["site","news","article-9","premium"]}
{"id":20,"state":"deleted","version":"retired/v0","body_sha256":"...","tags":["site","old","retired"]}
{"id":24,"state":"cancelled","version":"cancelled/v0","body_sha256":"...","tags":["site","cancelled","example"]}
{"id":25,"state":"failed","version":"failed/v0","body_sha256":"...","tags":["site","failed","example","fourth"]}
```

Use unsigned integer IDs and generations, never floating-point values. Each attempt needs a distinct ID, exact body SHA-256 and distinct HTTP-token tags.

| Object state | Expected stored records |
|---|---|
| `retained` | All three object records (`meta`, `fixed`, `body`), exact tags and matching body hash, even if a purge has made the object stale; see the cleanup exceptions below |
| `deleted`, `cancelled`, `failed` | No object records |

An HTTP response carrying `hogan.object_id()` proves the ID was reserved; it does not prove the save committed. The audit must detect attempts that never reached storage.

Provide the complete retained purge history and independently expected floor and high-water values, including floor raises and repeated purges. A missing older generation fails even if the highest remains, except for permitted retirement with `--walk on` as described below. Do not infer those expectations from the database being audited. Empty history has no persisted floor/high records and uses zero in the ledger.

`boundary` must be `intermediate` or `covered`; the tool checks both the same way and copies the value to its report. The label does not prove coverage. A historical `index_enabled` field is accepted but ignored.

## Auditing a store that used background cleanup

Tell the verifier the strongest `walk=` mode the store used at any time covered by the ledger, not merely its setting at shutdown. Use `--walk off`, `--walk count`, `--walk kill` or `--walk on`; Python test helpers pass `walk=` to `audit()`. A tagged store with no explicit setting now uses `kill`.

The verifier defaults to `off`, which requires every object and history entry described above. Forgetting the flag therefore makes the check stricter. `count` follows the same rules because it changes nothing. The JSON report records the chosen mode.

With `--walk kill` or `--walk on`, a `retained` object covered by the ledger’s own floor or tag generations may have all three records or none. The ledger, not the store’s remaining history, determines whether it was purged. A missing unpurged object or a partial set of records still fails as `missing_primary`. `purged_absent` counts purged objects whose records are all gone.

With `--walk on`, a ledger history entry may also be absent, provided:

- It is not the newest generation. The stored high-water mark and highest retained generation must still match the ledger’s `high`.
- No different generation for that tag replaces it in the store.
- No object left on disk carries that tag with an ID older than the missing generation. Such an object would become reusable after retirement; the audit reports `history_still_needed`, including the tag, generation and lowest affected ID.

`history_retired` counts absent entries meeting those rules. With `--walk kill`, every expected history entry must remain. In all modes, unexpected history still fails as `history_mismatch`, and any stored object marked `deleted`, `cancelled` or `failed` still fails as `unexpected_primary`.

## Run and interpret the result

```sh
python3 -I tools/hogan_cleanup_verify.py /data/store.db \
    --store-id node-a/rebuild-42 --ledger /evidence/ledger.jsonl --walk kill
```

This example audits the default tagged-store cleanup mode. Adjust `--walk` for the store’s actual history.

Keep the full JSON report and its ledger/checkpoint hashes, including failed audits. Exit status is `0` for all declared checks passing, `1` for logical mismatches and `2` when prerequisites or parsing prevent the audit.

The audit detects missing whole objects, unexpected or malformed records, wrong tags or body hashes, inconsistent record lengths, checkpoint mismatch, history mismatch and retired entries still needed by saved objects.

`invalidated_primaries` counts retained objects covered by a purge generation or floor. `valid_primaries` means valid against that history only: it does not validate TTLs, bans, HTTP headers, URL hashes or bytes actually delivered. Those require versioned HTTP checks and recovery tests.

The report also records allocated directory bytes, filesystem availability and RocksDB’s per-family SST/blob/live-data estimates. These describe one checkpoint. They do not prove that disk space has finished being reclaimed, measure write amplification or replace observations over a workload and drain interval. Separately sampled counters cannot establish a consistent checkpoint.

The verifier bounds its SQLite cache so memory does not grow with object count; allow temporary disk proportional to ledger and record count. It releases iterators, snapshot, database and temporary storage before exit. Remove diagnostic checkpoints after transferring and verifying their evidence: retained SST and blob files can delay physical reclamation.

Run `scripts/docker-test-cleanup-verifier.sh` for deterministic verifier fault fixtures. See the [build guide](building.md) for its environment.
