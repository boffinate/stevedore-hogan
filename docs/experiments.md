# Experimental switches

Two storage options exist so that one build can be measured with and without a change. They are not part of Hogan's supported options: either may change its name, its meaning or disappear, and they are not qualified for production use. Unset storage options use the defaults below.

These options appear in the `vinyld` command line, which benchmark harnesses record.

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

## Defaults and tuning

The supported settings `small_memtable_div=`, `flush_threads=` and `read_filter=` are described in the [storage options](../README.md#options). Measure changes with your workload, keeping the memory budget and storage configuration explicit.

When one of the buffers of `meta`, `fixed` or `tag_gen` is full and the one before it is still waiting for the single flush thread, which is busy with a body buffer, RocksDB stops all writes until that flush is done. A second flush thread takes the small buffer at once. For object families (`default`, `meta`, `fixed` and `body`), filters are omitted from files of the last level because most reads of an existing object find its key there; `tag_gen` keeps filters on its last level too because exact checks frequently miss for tags that have never been purged. Files written before a change of `read_filter=` keep what they have until a compaction rewrites them.

## Running the test suite with other values

`HOGAN_EXPERIMENT_SUITE` accepts `body_memtables=`, `read_pin_l0=`, `flush_threads=`, `small_memtable_div=` and `read_filter=`. It builds Hogan with that list as the starting point of every store and runs the suite with it. For example, the earlier values:

```sh
HOGAN_EXPERIMENT_SUITE=flush_threads=1,small_memtable_div=8,read_filter=0 scripts/docker-test.sh
HOGAN_EXPERIMENT_SUITE=flush_threads=1,small_memtable_div=8,read_filter=0 HOGAN_DEBUG=0 scripts/docker-test.sh
```

A store's own options are read after the list and win over it. The build goes to the output directory of the other settings with `-experiments` added, for example `.work/hogan-production-experiments`. A build made this way must not be measured or installed: its defaults differ from the documented ones.

`tests/hogan_experiment_options.vtc` checks the defaults a store reports when it opens, that each option refuses values outside its range, that the defaults and other values reach RocksDB's `OPTIONS` file, and that a store opened with other values restores its objects after a clean stop.
