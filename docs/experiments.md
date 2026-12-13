# Experimental switches

These switches exist so that one build can be measured with and without each change. They are not part of Hogan's supported options: any of them may change its name, its meaning or disappear, and none has been through the qualification tests. Every one is off unless set, and a store that sets none of them opens RocksDB with exactly the settings it had before the switches were added.

Prefer the storage options to the environment variables. The options appear in the `vinyld` command line, which benchmark harnesses record; the environment does not.

## Storage options

Append these to `-s hogan=...` like any other option, for example `wal=0,wal_sync_once=1,flush_threads=2`. A value outside the range given is refused at start.

| Option | Not set | What it changes |
|---|---|---|
| `wal_sync_once=0\|1` | `0` | `1` synchronises the empty write-ahead log once when the store opens. Needs `wal=0`. Until some sync has covered the current log file, RocksDB synchronises the log's directory before every memtable flush, and with `wal=0` nothing else ever does. With `wal=1` the option is refused: each new log file would put the directory sync back. |
| `flush_threads=<1–4>` | one flush thread | Number of RocksDB threads that flush memtables. Compactions keep their three threads. `1` gives the same limits as leaving the option out. |
| `small_memtable_div=<1–64>` | `8` | The write buffers of `meta`, `fixed` and `tag_gen` are `memtable=` divided by this. `4` doubles them, `2` quadruples them. Each family can hold two buffers. The default family's buffers with `wal=0` stay at one eighth of `memtable=`. |
| `body_memtables=<2–8>` | `3` | How many full write buffers of `memtable=` bytes the body family may have waiting for a flush before RocksDB stops writes. With more than three, RocksDB also slows writes once one buffer short of that. |
| `read_filter=<0–20>` | `0`, no filters | Bloom filter bits per key for new table files, in every column family, except files in the last level. Most reads of an object that exists find its key in the last level, where a filter would only cost memory; the filters that help are those of the newer files such a read has to pass first. Files written before the option was set keep no filter until a compaction rewrites them. |
| `read_pin_l0=0\|1` | `0` | `1` keeps the index and filter blocks of level-0 table files pinned in memory while the files are open, so that they cannot be evicted from the block cache. |

Memory to allow for, beside the figures in [memory sizing](memory.md#rocksdb-buffers):

- `body_memtables=<n>` allows `n × memtable` for bodies in place of `3 × memtable`.
- `small_memtable_div=<d>` allows `2 × memtable/d` in place of `2 × memtable/8` for each of `meta` and `fixed`, and for `tag_gen` with tags enabled.
- Filter blocks from `read_filter=` are held in the shared `blockcache=` budget. Blocks pinned by `read_pin_l0=1` are counted there too but cannot be evicted.

The reserve that [`disk=`](storage-limits.md#limiting-disk-use) keeps free is still calculated for three body buffers and for small buffers of one eighth of `memtable=`. With `body_memtables=` above 3 or `small_memtable_div=` below 8 it is too small by the extra buffer bytes.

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

## Running the test suite with the options on

`HOGAN_EXPERIMENT_SUITE` builds Hogan with a list of these options as the starting point of every store, and runs the suite with it:

```sh
HOGAN_EXPERIMENT_SUITE=wal_sync_once=1,flush_threads=2,small_memtable_div=4,read_filter=10 scripts/docker-test.sh
HOGAN_EXPERIMENT_SUITE=wal_sync_once=1,flush_threads=2,small_memtable_div=4,read_filter=10 HOGAN_WAL_SUITE=0 HOGAN_DEBUG=0 scripts/docker-test.sh
```

A store's own options are read after the list and win over it. `wal_sync_once=1` from the list applies only to stores that run with `wal=0`, so in a suite whose stores keep the log it does nothing; combine it with `HOGAN_WAL_SUITE=0` to exercise it. The build goes to the output directory of the other settings with `-experiments` added, for example `.work/hogan-production-nowal-experiments`. A build made this way must not be measured or installed: its defaults differ from the documented ones.

`tests/hogan_experiment_options.vtc` checks that each option refuses values outside its range, that the values reach RocksDB's `OPTIONS` file, and that a store opened with them restores its objects after a clean stop.
