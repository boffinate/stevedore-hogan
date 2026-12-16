# Storage format

This reference describes format 5 for developers and diagnostic tools. Operators should read the [compatibility rules](#compatibility) before reusing a database across builds.

## Object records

Each saved object has one record in each of `meta`, `fixed` and `body`, keyed by an 8-byte big-endian object ID. The three records are saved together in one batch and deleted together when the object is freed. Hogan's numeric structure fields use host byte order; copied Vinyl attributes retain Vinyl's encoding, and packed tags use their own versioned encoding.

| Column family | Contents | Record size | When written |
|---|---|---|---|
| `meta` | `HGM5` magic, version, origin time, TTL, grace, keep and ban time | 40 bytes | At save, relevant TTL/ban changes, and restoration that moves the object to the newest ban |
| `fixed` | `HGF5` magic, version, attribute-presence bits, URL digest, body length, VXID, Vary length, object flags, Hogan flags, attribute-block length, raw Vary encoding and versioned packed tag digests | 64 bytes plus Vary and packed tags | Once at save |
| `body` | `HGA5` magic, version, header and ESI lengths, gzip bits and last-modified time, followed by headers, ESI data and body | 56-byte prefix plus headers, ESI data and body | Once at save |

Bit 0 of the Hogan flags marks a tagged object. Packed tags are sorted, distinct 128-bit digests, or an explicit untagged encoding. The fixed record’s attribute-block length covers the headers and ESI data in the body record.

A TTL or ban change rewrites only `meta`, built from Vinyl’s objcore without loading headers. `meta` and `fixed` values stay in SST files. Only the `body` family uses BlobDB, so restoration and Vary matching do not need a blob read.

A complete reload is one RocksDB `Get` of the `body` value. If headers are already resident, Hogan copies just the body from that value.

## Purge history and IDs

The `tag_gen` family maps each 16-byte tag digest to its latest purge generation, encoded as an 8-byte big-endian integer. The `default` family stores the history floor and high-water mark under `tag_gen_floor` and `tag_gen_high`, also as 8-byte big-endian integers. A purge writes its generations and both boundary records in one batch.

By default, a purge's history skips the write-ahead log like every other write and reaches disk at a flush; with `wal=1` a purge synchronises its own WAL batch before acknowledgement, independently of ordinary `sync=` (see [the write-ahead log](persistence.md#the-write-ahead-log)). With `walk=on`, background cleanup can remove history entries that no object or active fetch needs. It waits for prior queued writes before retiring history and, with `wal=1`, synchronises the WAL. It retains the newest generation for startup validation. The retirement itself need not synchronise: losing that removal in a crash restores an unnecessary invalidation, which is safe. See [tag invalidation](disk-tags.md) for the comparisons and publication ordering.

The `default` family also holds Vinyl’s bans and `id_mark`. `id_mark` is a durable reservation boundary for object IDs. A save reaching that boundary advances it by 1,048,576 IDs in the same batch. On startup, the allocator starts at that mark or above the largest saved object ID, purge high-water mark or floor, whichever is higher. An ID that reached disk is never reused, even after deleting the newest objects or clearing an incompatible object format. When the store is emptied after a stop that was not clean, IDs carry on above a bound the marker file records, which the running child keeps at least one ID ahead of every ID it issues. Stores from builds without the mark acquire one at startup.

## Restoration

Restoration happens only after a clean stop. A start that finds the file `hogan.open` in the directory empties the store instead: see [the marker](persistence.md#the-marker). The rest of this section describes a start after a clean stop. Restoration runs inside Vinyl's opening of the store and ends before the child answers the manager; see [restart](persistence.md#restart).

The loader reads `meta` and `fixed` side by side and restores each usable object as a stub. It does not read bodies. With `objects=` or `disk=`, a preliminary newest-first scan selects records that fit before ordinary restoration begins, unless the last clean stop recorded a store that fits (see [skipping the capacity scan](persistence.md#skipping-the-capacity-scan)).

The restore log reports object and skip counts, total time, and two intervals: the capacity scan and loading. It ends with whether the scan ran and why; `g_restore_scan` gives the same as a number. `c_restored`, `c_restore_skip` and `c_restore_newest` become final when `g_loaded` becomes 1. This flag also becomes 1 for an empty store; it means the loader ended, not that it succeeded. Loader metadata updates may still be queued afterward.

### Ban references

Vinyl adds an empty placeholder ban at startup. If every ban newer than an object’s saved ban is already completed, the loader attaches the object to the newest ban and queues its updated `meta` record before making it visible. Otherwise it preserves the old ban reference, so lookup still tests newer active bans such as those using `req.*`.

This costs one metadata write for each moved object, but avoids taking Vinyl’s ban lock and writing metadata on its first hit. The update must persist: when nothing references an old completed ban, Vinyl can retire it and omit it from a later saved ban list. An object record still naming that retired ban would be rejected at the next start. `c_restore_newest` counts moved objects.

Hogan snapshots the newest ban and newest unfinished-ban time during storage open on the CLI thread. It does not change Vinyl’s ban list. Vinyl holds its ban list from its own start until it has reported the placeholder ban, which it does after Hogan's open returns, so no ban is retired while the loader runs. The loader queues the updated records before the placeholder ban reaches disk, by its own key or in a ban-list export. A crash before then leaves the marker, so the next start empties the store. A stop is clean only once that ban is on disk, so a store that is restored always holds it.

The loader waits for room once its [metadata-queue limit](persistence.md#queued-writes) is reached. While batch writes fail it does not wait: an object whose update cannot be queued keeps its saved ban, as it does when the update cannot be allocated.

Two persistent Hogan stores in one child are unsupported: the second store’s restoration can add bans after the first has taken its snapshot.

## Compatibility

Hogan does not migrate earlier object formats. At the first incompatible magic or version, it range-deletes all object records and keeps the bans. `c_restore_skip` counts dropped records. Tag-configuration resets also clear objects while retaining allocator ordering and purge history.

The expected column families are `default`, `meta`, `fixed`, `body` and `tag_gen`. RocksDB refuses a database with additional families, including `tag_objects` and `object_tags` from historical builds that retained a tag index. The log names those families; the child then fails with `hogan: cannot open RocksDB`.

Use a new empty database directory for an incompatible store. Keep the old one only as long as needed for diagnosis or rollback. Reusing any older snapshot of a tagged cache requires [invalidation replay](production-readiness.md#startup-and-replay) before serving its content.
