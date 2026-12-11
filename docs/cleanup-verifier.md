# Exact store verifier

`tools/hogan_cleanup_verify.py` audits a stopped format-5 store against an externally supplied ledger. It uses RocksDB's C API directly and independent Python wire parsers; it does not call Hogan's generation implementation. `libhogan.so` exports nothing of the RocksDB linked into it, so the verifier loads a shared RocksDB of its own: the file named in `HOGAN_ROCKSDB_LIB`, which must be the `tools/librocksdb.so` that `scripts/build-rocksdb.sh` builds from the same source as Hogan's copy. The file `.work/rocksdb/current` in the built tree names the directory that holds it. The verifier stops if the variable is unset or names no file, and never loads a system RocksDB. Run it inside the documented Docker image on the remote server. `scripts/docker-test-cleanup-verifier.sh` exercises deterministic fault fixtures there.

The verifier holds the same POSIX lock as a cache writer, opens the five column families read-only, and uses one snapshot for every logical read. Keep the database stopped for the entire audit or supply an immutable checkpoint. It releases iterators, snapshot, database and temporary SQLite storage before exiting. It never compacts. Do not keep a diagnostic checkpoint after its evidence has been transferred and verified: retained SST/blob files can delay physical reclamation.

## Witness ledger

Use newline-delimited JSON. The first row declares the cut; every subsequent row declares an expected retained generation or one object attempt. The external controller owns the store incarnation, acknowledged purge history, exact object IDs, origin versions and tag sets, committed deletion history, and proof that producers stopped before the cut. Finalising a ledger by enumerating whatever records happen to remain in the audited database cannot detect a lost whole object and is insufficient evidence.

`--describe DATABASE` prints sequence, RocksDB IDENTITY, CURRENT/MANIFEST and database-content fingerprints for binding a ledger to a stopped checkpoint. It does not produce an audit or independent correctness evidence. Record custody and hashes of the checkpoint together with the independently obtained witnesses. The content fingerprint includes WAL, SST, blob, manifest, options and identity files so divergent copies sharing a RocksDB IDENTITY cannot silently share a cut. Fingerprinting reads all database files and needs a separate bounded audit window.

Example header (replace every fingerprint and sequence with the described checkpoint):

```json
{"type":"checkpoint","store":"node-a/rebuild-42","sequence":123,"identity_sha256":"...","manifest_sha256":"...","checkpoint_sha256":"...","boundary":"covered","witness":"external-ledger-cut-17","floor":0,"high":22}
{"type":"generation","tag":"news","generation":22}
{"id":19,"state":"retained","version":"article-9/v0","body_sha256":"...","tags":["site","news","article-9"]}
{"id":23,"state":"retained","version":"article-9/v1","body_sha256":"...","tags":["site","news","article-9","premium"]}
{"id":20,"state":"deleted","version":"retired/v0","body_sha256":"...","tags":["site","old","retired"]}
{"id":24,"state":"cancelled","version":"cancelled/v0","body_sha256":"...","tags":["site","cancelled","example"]}
{"id":25,"state":"failed","version":"failed/v0","body_sha256":"...","tags":["site","failed","example","fourth"]}
```

IDs and generations are unsigned integers, never floating-point numbers. Each object attempt needs a distinct ID and exact origin body SHA-256. Tags are distinct RFC tokens; their cardinality is per object. A `retained` row requires all three primaries, with the exact tag set packed in its fixed record, even when its generation is invalidated, unless the store ran with the walker (next section). `deleted`, `cancelled` and `failed` require no primaries. A response carrying an object ID alone is a reservation witness, not a persistence acknowledgement; the ledger and audit must detect attempts that never committed.

Provide the complete expected retained history and independent floor/high values for the cut, including floor raises and duplicate purges. A lost nonmaximum generation must fail the audit, unless the store ran with `walk=on` and the walker could have retired it (next section). Do not infer expected invalidations from the inspected store's own surviving history. An empty history has no persisted floor/high records and uses zero in the ledger.

## Stores run with the walker

The background walker deletes things a ledger expects, so the audit must be told the store's `walk=` setting with `--walk off|count|kill|on` (`walk=` argument of `audit()` for test helpers). Give the strongest setting any run of the store used since the ledger began; a store with `tags=` that does not set `walk=` runs `kill`. The default is `off`, the strictest, so that a forgotten `--walk` can only make an audit fail, never let one pass that should not. `off` and `count` are held to every rule above: `count` deletes nothing.

With `--walk kill` or `--walk on`, a `retained` object that the ledger's own purges cover (its ID is below the floor, or below the generation of one of its tags) may have all three primaries or none. Missing some but not all still fails as `missing_primary`, and so does a missing object that no purge covers. The report counts the purged objects found gone in `purged_absent`.

With `--walk on`, an entry of the ledger's history may also be gone from `tag_gen`, but only if the walker could have retired it:

- it is not the newest entry: an entry at the ledger's `high` generation must be there, and the stored high-water mark must still equal the ledger's `high` and the highest generation left;
- no other generation for the same tag is in the store in its place;
- no object left in the store carries the tag with an ID below the entry's generation. Such an object would be served again once the entry is gone, so its presence fails the audit as `history_still_needed`, naming the tag, the generation and the lowest such object ID.

The report counts the entries found gone in this way in `history_retired`. Everything else is checked as without the walker: an object the ledger marks `deleted`, `cancelled` or `failed` that is on disk still fails as `unexpected_primary`, and an entry in the store that the ledger does not have still fails as `history_mismatch`. With `--walk kill`, every entry must still be there.

## Results and limits

The header's `boundary` must be `intermediate` or `covered` and is copied to the report; both are checked the same way. The audit fails on missing whole objects, unexpected primaries, malformed records, fixed-record tags that differ from the ledger, body/version hash mismatches, fixed/body length mismatches, checkpoint mismatch, history mismatch, or a retired entry still needed. A ledger header may still carry `index_enabled`; the verifier ignores it. The report names the `walk` setting it was given.

`invalidated_primaries` counts retained primary objects covered by the floor or a generation. `valid_primaries` means generation-valid only; it does not validate TTL, bans, stored HTTP headers, URL hashes or actual delivered bytes. Those need the versioned HTTP witness and recovery tests.

The report includes allocated directory bytes, filesystem availability and per-family RocksDB SST/blob/live-data estimates. These are one checkpoint's observations, not proof of physical convergence, write amplification or a normal compaction recovery procedure. Measure those over the declared workload and drain separately. Independently sampled VSC gauges cannot establish a consistent checkpoint by themselves.

Run the audit with:

```sh
HOGAN_ROCKSDB_LIB=/hogan/.work/rocksdb/$(cat /hogan/.work/rocksdb/current)/tools/librocksdb.so \
  python3 -I tools/hogan_cleanup_verify.py /data/store.db --store-id node-a/rebuild-42 --ledger /evidence/ledger.jsonl --walk kill
```

Exit 0 means all declared checks passed, 1 means logical mismatches, and 2 means the audit could not establish its prerequisites or parse the data. Preserve the full JSON and its ledger/checkpoint hashes, including failures. The verifier's bounded SQLite cache keeps memory independent of the object population; allow temporary disk proportional to the exact ledger and primary rows.
