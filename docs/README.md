# Hogan documentation

Start with the [project README](../README.md) for an introduction, a launch example and the storage options.

## Use and operate Hogan

- [Building and testing](building.md): prepare the Docker environment, build, install and run tests.
- [Memory sizing and disk reads](memory.md): allow for RocksDB and object overhead, understand eviction, and refetch after read failures.
- [Object and disk limits](storage-limits.md): set capacity targets and understand what happens when saves stop.
- [Persistence and restart](persistence.md): understand queued writes, crash recovery, bans and storage errors.
- [Tag invalidation](disk-tags.md): label origin responses and invalidate them by tag.
- [Background cleanup](background-cleanup.md): remove invalidated objects, optionally retire purge history, and monitor the work.
- [Deployment and recovery](production-readiness.md): keep a restarting or uncertain tagged cache out of service until it is safe to reuse its content.
- [Monitoring](monitoring.md): find counters for memory, save queues, disk pressure and recovery.

## Develop and investigate

- [Storage format](storage-format.md): records, object IDs, restoration and format compatibility.
- [Testing and fault injection](testing.md): debug switches and WAL error fixtures.
- [Experimental switches](experiments.md): unsupported storage options and environment variables for measuring write-path and read-path changes, and the measurements behind the write and read defaults.
- [Checking a stopped database](cleanup-verifier.md): compare stored objects and purge history with an independent record of expected contents.

## Test and benchmark records

These describe specific builds and workloads. They do not guarantee another deployment’s capacity or latency.

- [Deployment qualification](qualification.md): the tested single-store profile, recovery tests and canary results.
- [Tag implementation validation](tag-validation.md): test coverage and earlier purge measurements.
- [Tag benchmark protocol](generational-tags-benchmark.md): the historical comparison plan and its workload definitions.
- [Tag benchmark results and limits](generational-tags-acceptance.md): results at 1, 3 and 10 million objects, including the incomplete comparison.
- [Tag lookup performance](generational-tags-hit-cost.md): reader locking, RocksDB index tuning and pending-save lookup costs.
