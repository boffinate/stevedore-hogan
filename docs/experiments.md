# Experimental switches

Two storage options and a set of environment variables exist so that one build can be measured with and without a change. They are not part of Hogan's supported options: any of them may change its name, its meaning or disappear, and none has been through the qualification tests. Each is off unless set.

Prefer the storage options to the environment variables. The options appear in the `vinyld` command line, which benchmark harnesses record; the environment does not.

## Storage options

Append these to `-s hogan=...` like any other option. A value outside the range given is refused at start.

| Option | Not set | What it changes |
|---|---|---|
| `body_memtables=<2–8>` | `3` | How many full write buffers of `memtable=` bytes the body family may have waiting for a flush before RocksDB stops writes. With more than three, RocksDB also slows writes once one buffer short of that. |
| `read_pin_l0=0\|1` | `0` | `1` keeps the index and filter blocks of level-0 table files pinned in memory while the files are open, so that they cannot be evicted from the block cache. |

Memory to allow for, beside the figures in [memory sizing](memory.md#rocksdb-buffers):

- `body_memtables=<n>` allows `n × memtable` for bodies in place of `3 × memtable`.
- Blocks pinned by `read_pin_l0=1` are counted in the shared `blockcache=` budget but cannot be evicted.

The reserve that [`disk=`](storage-limits.md#limiting-disk-use) keeps free is calculated for the number of body buffers set.

## Defaults chosen by measurement

Five settings began as switches here and are now the defaults, described with the other [storage options](../README.md#options). Each can still be set to its earlier value to measure the difference.

| Default | Earlier value | What was measured |
|---|---|---|
| `wal=0` | `wal=1` | Without the write-ahead log each body reaches the disk once, not twice. See [the write-ahead log](persistence.md#the-write-ahead-log). |
| `wal_sync_once=1` (with `wal=0`) | `wal_sync_once=0` | The 2-million-object fill ran about 3% faster. Without it RocksDB synchronises the log's directory before every memtable flush. |
| `small_memtable_div=4` | `small_memtable_div=8` | A further 1 to 4% on the fill. The write buffers of `meta`, `fixed` and `tag_gen` are twice the size, so they flush half as often. |
| `flush_threads=2` | `flush_threads=1` | With the two above, 9 to 10% on the fill in all. The times a fill of 2 million objects had its writes stopped by RocksDB fell from 460–496 to 35–49, and the 99.9th percentile of fill latency from 33 ms to 10 ms, with the same peak memory and the same bytes written to the device. |
| `read_filter=10` | `read_filter=0` | Bloom filters cut the read cost of each table file not yet merged into the last level from about 2.6–3.5 µs to about 0.8 µs. |

The figures are medians of three runs each on the benchmark server, at `wal=0`, with a `512M` RAM size, `memtable=16M` and 15,000-byte objects. They describe that workload, not another.

When one of the buffers of `meta`, `fixed` or `tag_gen` is full and the one before it is still waiting for the single flush thread, which is busy with a body buffer, RocksDB stops all writes until that flush is done. A second flush thread takes the small buffer at once. Filters are written for every column family except in files of the last level: most reads of an object that exists find its key there, where a filter would only cost memory, and the filters that help are those of the newer files such a read has to pass first. Files written before a change of `read_filter=` keep what they have until a compaction rewrites them.

## Environment variables

These reach RocksDB settings that no storage option covers. Hogan reads them from the environment of the cache process when the store opens, does not check their values, and logs one line, `hogan: experimental setting NAME=value`, for each that is set. Unset or empty leaves the setting alone. No planned test uses them.

| Variable | What it sets |
|---|---|
| `HOGAN_X_BYTES_PER_SYNC` | `bytes_per_sync`, in bytes. |
| `HOGAN_X_FILE_BUFFER` | `writable_file_max_buffer_size`, in bytes. |
| `HOGAN_X_BLOB_FILE_BUFFER` | The body family's `blob_file_writable_file_max_buffer_size`, in bytes. |
| `HOGAN_X_BLOB_FILE_SIZE` | The body family's `blob_file_size`, in bytes, in place of 256 MiB. |
| `HOGAN_X_BODY_MERGE` | The body family's `min_write_buffer_number_to_merge`. |
| `HOGAN_X_BODY_TARGET_FILE` | The body family's `target_file_size_base`, in bytes. |
| `HOGAN_X_BODY_L0_TRIGGER` | The body family's `level0_file_num_compaction_trigger`. |
| `HOGAN_X_PIPELINED` | `0` turns `enable_pipelined_write` off. |

## Running the test suite with other values

`HOGAN_EXPERIMENT_SUITE` builds Hogan with a list of these options, and of the four tuning options above, as the starting point of every store, and runs the suite with it. For example, the earlier values:

```sh
HOGAN_EXPERIMENT_SUITE=wal_sync_once=0,flush_threads=1,small_memtable_div=8,read_filter=0 scripts/docker-test.sh
HOGAN_EXPERIMENT_SUITE=wal_sync_once=0,flush_threads=1,small_memtable_div=8,read_filter=0 HOGAN_WAL_SUITE=1 HOGAN_DEBUG=0 scripts/docker-test.sh
```

A store's own options are read after the list and win over it. `wal_sync_once=1` from the list applies only to stores that run with `wal=0`. The build goes to the output directory of the other settings with `-experiments` added, for example `.work/hogan-production-wal-experiments`. A build made this way must not be measured or installed: its defaults differ from the documented ones.

`tests/hogan_experiment_options.vtc` checks the defaults a store reports when it opens, that each option refuses values outside its range, that the defaults and other values reach RocksDB's `OPTIONS` file, and that a store opened with other values restores its objects after a clean stop.
