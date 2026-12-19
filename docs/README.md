# Hogan documentation

Start with the [project README](../README.md) for a quick overview and launch example.

## Learn

- [How Hogan works](how-hogan-works.md): visual walkthrough of RAM stubs, disk reloads, clean stops, disk limits, and tag invalidation.
- [Hogan compared to alternatives](comparison.md): feature table and benchmark charts comparing Vinyl `malloc`, Fellow, and Hogan.

## Operate

- [Building and installing](building.md): build with Docker, test against packaged Vinyl, and install the libraries.
- [Memory sizing and disk reads](memory.md): budget RAM beyond the body limit, tune RocksDB buffers, and handle disk read failures.
- [Object and disk limits](storage-limits.md): configure `objects=` and `disk=`, understand unsaved-object budgets, and tune blob garbage collection.
- [Persistence and restart](persistence.md): keep cached objects across clean stops, size `startup_timeout`, and check format compatibility.
- [Tag invalidation](disk-tags.md): configure `tags=`, purge related objects, size the tag filter, and run the background reaper.
- [Tag recovery and production rollout](tag-recovery.md): replay missed purges with `readiness=required` and recover from storage write errors.

## Reference

- [Storage options](options.md): all 19 `-s hogan=...` options, defaults, and compatibility notes.
- [VMOD reference](vmod-reference.md): all eight `hogan.*` VCL functions.
- [Monitoring](monitoring.md): `HOGAN.<store-name>.*` counters and gauges for memory, queues, disk pressure, tags, and restarts.
