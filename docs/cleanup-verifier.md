# Exact cleanup verifier

`tools/hogan_cleanup_verify.py` audits a stopped format-5 store against an externally supplied ledger. It uses RocksDB's C API directly and independent Python wire parsers; it does not call Hogan's index collector or generation implementation. Run it inside the documented Docker image on the remote server. `scripts/docker-test-cleanup-verifier.sh` exercises deterministic fault fixtures there.

The verifier holds the same POSIX lock as a cache writer, opens all seven column families read-only, and uses one snapshot for every logical read. Keep the database stopped for the entire audit or supply an immutable checkpoint. It releases iterators, snapshot, database and temporary SQLite storage before exiting. It never compacts. Do not keep a diagnostic checkpoint after its evidence has been transferred and verified: retained SST/blob files can delay physical reclamation.

## Witness ledger

Use newline-delimited JSON. The first row declares the cut; every subsequent row declares an expected retained generation or one object attempt. The external controller owns the store incarnation, acknowledged purge history, exact object IDs, origin versions and tag sets, committed deletion history, and proof that producers stopped and cleanup covered the cut. Finalising a ledger by enumerating whatever records happen to remain in the audited database cannot detect a lost whole object and is insufficient evidence.

`--describe DATABASE` prints sequence, RocksDB IDENTITY, CURRENT/MANIFEST and database-content fingerprints for binding a ledger to a stopped checkpoint. It does not produce an audit or independent correctness evidence. Record custody and hashes of the checkpoint together with the independently obtained witnesses. The content fingerprint includes WAL, SST, blob, manifest, options and identity files so divergent copies sharing a RocksDB IDENTITY cannot silently share a cut. Fingerprinting reads all database files and needs a separate bounded audit window.

Example header (replace every fingerprint and sequence with the described checkpoint):

```json
{"type":"checkpoint","store":"node-a/rebuild-42","sequence":123,"identity_sha256":"...","manifest_sha256":"...","checkpoint_sha256":"...","boundary":"covered","witness":"external-ledger-cut-17","index_enabled":true,"floor":0,"high":22}
{"type":"generation","tag":"news","generation":22}
{"id":19,"state":"retained","version":"article-9/v0","body_sha256":"...","tags":["site","news","article-9"]}
{"id":23,"state":"retained","version":"article-9/v1","body_sha256":"...","tags":["site","news","article-9","premium"]}
{"id":20,"state":"deleted","version":"retired/v0","body_sha256":"...","tags":["site","old","retired"]}
{"id":24,"state":"cancelled","version":"cancelled/v0","body_sha256":"...","tags":["site","cancelled","example"]}
{"id":25,"state":"failed","version":"failed/v0","body_sha256":"...","tags":["site","failed","example","fourth"]}
```

IDs and generations are unsigned integers, never floating-point numbers. Each object attempt needs a distinct ID and exact origin body SHA-256. Tags are distinct RFC tokens; their cardinality is per object. A `retained` row requires all three primaries and the exact tag set in both index directions, even when its generation is invalidated. `deleted` requires no primaries and may have orphan memberships at an intermediate cut. `cancelled` and `failed` require no primaries or memberships. A response carrying an object ID alone is a reservation witness, not a persistence acknowledgement; the ledger and audit must detect attempts that never committed.

Provide the complete expected retained history and independent floor/high values for the cut, including floor raises and duplicate purges. A lost nonmaximum generation must fail the audit. Do not infer expected invalidations from the inspected store's own surviving history. An empty history has no persisted floor/high records and uses zero in the ledger.

## Results and limits

An `intermediate` boundary can report known orphan rows without failing. A `covered` boundary requires zero orphans in both directions. Both modes fail on missing live memberships, unexpected or asymmetric memberships, missing whole objects, unexpected primaries, malformed records, body/version hash mismatches, fixed/body length mismatches, checkpoint mismatch or history mismatch. With `index_enabled=false`, no membership is expected, while fixed-record tags and history remain checked.

`invalidated_primaries` counts retained primary objects covered by the floor or a generation. `valid_primaries` means generation-valid only; it does not validate TTL, bans, stored HTTP headers, URL hashes or actual delivered bytes. Those need the versioned HTTP witness and recovery tests. Orphans count memberships per direction, including mixed three/four-tag replacements; they are not `3 × (saves − objects)`.

The report includes allocated directory bytes, filesystem availability and per-family RocksDB SST/blob/live-data estimates. These are one checkpoint's observations, not proof of physical convergence, write amplification or a normal compaction recovery procedure. Measure those over the declared workload and drain separately. Independently sampled VSC gauges cannot establish a consistent checkpoint or external cleanup coverage by themselves.

Run the audit with:

```sh
python3 -I tools/hogan_cleanup_verify.py /data/store.db --store-id node-a/rebuild-42 --ledger /evidence/ledger.jsonl
```

Exit 0 means all declared checks passed, 1 means logical mismatches, and 2 means the audit could not establish its prerequisites or parse the data. Preserve the full JSON and its ledger/checkpoint hashes, including failures. The verifier's bounded SQLite cache keeps memory independent of the membership population; allow temporary disk proportional to the exact ledger and index rows.
