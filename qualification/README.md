# Additional test tools

The main regression, fault-injection, model and mutation suites live in `scripts/`; see [building](../docs/building.md) and [testing](../docs/testing.md). The tools here provide additional gzip, capacity-pressure and safe-empty recovery checks. They do not establish production capacity or latency guarantees.

Run these tools inside Docker on Linux or through OrbStack. Build the tree first with `HOGAN_DEBUG=0 scripts/docker-test.sh`. This prepares `.work/vinyl-prefix`, `.work/hogan-production` and the pinned RocksDB library used by the stopped-store verifier. Use the build image named by `scripts/docker-image.sh`.

## Gzip probe

`gzip_probe.py` fetches eight keys with and without gzip support, checks the delivered representations, stops the cache cleanly and compares stored bodies with the HTTP witnesses. It uses `payload.py` for deterministic bodies and `origin.py` for the test server.

Choose a fresh output directory. From the repository root, with `HOGAN_IMAGE` set to the build image:

```sh
mkdir -p .work/gzip-evidence
rocksdb=$(cat .work/rocksdb/current)
docker run --rm --label ai.ephemeral=true --network none \
  --ulimit nofile=524288:524288 --memory 12g --memory-swap 12g --cpus 8 \
  --tmpfs /instance:exec,size=512m \
  -e HOGAN_ROCKSDB_LIB="/hogan/.work/rocksdb/$rocksdb/tools/librocksdb.so" \
  -v "$PWD:/hogan:ro" -v "$PWD/.work/gzip-evidence:/data" \
  "$HOGAN_IMAGE" timeout 300 python3 /hogan/qualification/gzip_probe.py \
  --out /data/gzip-check --prefix /hogan/.work/vinyl-prefix \
  --lib-dir /hogan/.work/hogan-production \
  --verifier /hogan/tools/hogan_cleanup_verify.py --instance /instance
```

The output includes request witnesses, effective storage options, build identities, counters and the stopped-store inspection. Keep the log and exit status when a run fails.

## Pressure and safe-empty recovery

`run-pressure.sh PROFILE` runs the capacity and disk-pressure fixtures. `run-safe-empty.sh PROFILE` runs the safe-empty recovery fixture. `PROFILE` is `debug`, `production` or `asan`; build that profile with the repository's Docker scripts first.

Run the wrappers inside a container with the built tree mounted at `/hogan`, a writable evidence directory at `/evidence`, and the instance storage needed by the fixtures. The wrappers print binary hashes before and after the run. The pressure wrapper selects the tree's pinned RocksDB for its audit. ASan runs require fresh evidence subdirectories and fail if a sanitizer report appears.

The test origin disables Nagle, buffers each response and allows a backlog of 1,024 connections. This avoids attributing delayed-ACK waits and connection retries to cache refill latency.
