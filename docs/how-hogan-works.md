# How Hogan works

Hogan is a persistent storage backend (stevedore) for Vinyl Cache. It keeps hot response bodies in RAM and stores saved objects on-disk in RocksDB.

This guide explains the main parts of Hogan and how they fit together. For exact tuning flags and procedures, follow the links at the end of each section.

## RAM, stubs, and disk

Vinyl Cache keeps a hash table of every cached URL in RAM. Hogan attaches a small in-memory **stub** to each Vinyl entry. The stub holds the object ID, `Vary` value, body length, and flags, so Vinyl can match requests and check expiry without touching disk.

The RAM size you pass in `-s hogan=hogan,/var/lib/hogan,2G` limits **cached bodies and headers in RAM**. It does not cover Vinyl's hash table, Hogan's stubs, RocksDB's memory buffers, or the tag filter.

```mermaid
flowchart LR
    subgraph VinylRAM["Vinyl + Hogan RAM (outside body cap)"]
        HT["Vinyl hash table (URL lookup, TTL)"]
        STUB["Hogan stubs (ID, Vary, length, flags)"]
        RDBRAM["RocksDB memtables + block cache + tag filter"]
    end

    subgraph BodyRAM["Hogan RAM cap (e.g. 2G)"]
        HOT["Hot object headers and bodies"]
    end

    subgraph Disk["RocksDB on disk"]
        META["meta CF (TTL, grace, keep, ban time)"]
        FIXED["fixed CF (URL digest, Vary, packed tags)"]
        BODY["body CF + BlobDB (headers, ESI, body)"]
        TAGGEN["tag_gen CF (latest purge generation per tag)"]
    end

    HT --> STUB
    STUB -. "if resident" .-> HOT
    STUB -. "if evicted from RAM" .-> BODY
    HOT -. "async save queue" .-> META
    HOT -. "async save queue" .-> FIXED
    HOT -. "async save queue" .-> BODY
```

Hogan has two different kinds of eviction:

- **RAM eviction (body demotion):** When the body RAM cap fills, Hogan drops idle bodies and headers that are already saved to RocksDB. The Vinyl entry and Hogan stub stay in RAM, and the object stays cached on disk. Objects that were never saved compete for the same RAM: when a fetch needs room, the idle object used longest ago goes, whichever kind it is. One that was never saved has no copy on disk, so it leaves the cache.
- **Capacity eviction (`objects=` or `disk=`):** When a capacity limit is reached, Vinyl's LRU removes the whole object from the hash table, RAM, and RocksDB. The next request must fetch from the origin.

See [Memory sizing and disk reads](memory.md) and [Object and disk limits](storage-limits.md).

## Request flow and disk reloads

Vinyl can find an evicted object through its stub. This example shows a body up to 1 MiB. Larger bodies have separate records for each piece.

```mermaid
sequenceDiagram
    participant Client
    participant Vinyl
    participant Hogan
    participant RocksDB
    participant Origin

    Client->>Vinyl: GET /product/123
    Vinyl->>Hogan: Look up object (stub in RAM)
    alt Body is in RAM
        Hogan-->>Vinyl: Serve directly from RAM
        Vinyl-->>Client: 200 OK + body
    else Body is on disk
        Note over Vinyl,Hogan: vcl_deliver calls hogan.stale() before headers go on the wire
        Vinyl->>Hogan: hogan.stale()
        Hogan->>RocksDB: Get body record (BlobDB)
        alt Disk read succeeds
            RocksDB-->>Hogan: Headers + body (evicts idle RAM bodies if needed)
            Hogan-->>Vinyl: Ready (false)
            Vinyl-->>Client: 200 OK + body
        else Disk read fails
            Hogan-->>Vinyl: Kill broken object, return true
            Vinyl->>Origin: Restart and fetch fresh copy
            Origin-->>Vinyl: 200 OK + body
            Vinyl-->>Client: 200 OK + body
        end
    end
```

Two VCL checks protect clients from broken disk reads, even when tags are disabled:

- In `vcl_deliver`, `hogan.stale()` checks the first piece before headers so Vinyl can restart on failure. For a large HTTP/1.1 or HTTP/2 response, Hogan checks subsequent pieces as it sends the body. A later disk failure interrupts the transfer and invalidates the object. HTTP/1.0 and ESI includes need the entire body checked before delivery.
- `hogan.stale()` in `vcl_backend_refresh` checks that an expired object's old disk body is readable before Vinyl copies it into a `304 Not Modified` response. If the read fails, `return (retry)` drops the conditional headers so the origin sends the full response.

See [Read failures](memory.md#read-failures).

## Writes and RocksDB layout

Hogan splits each object across three RocksDB column families, all keyed by the same 8-byte object ID:

- `meta`: mutable fields (TTL, grace, keep, ban time). A TTL or ban update rewrites only this tiny record.
- `fixed`: immutable metadata (URL digest, `Vary`, packed tag digests). Startup and the background tag reaper scan this without reading response bodies.
- `body` holds headers, ESI metadata and bodies up to 1 MiB in the record keyed by object ID. Larger bodies use separate records keyed by that ID and a four byte piece index. The writer commits all the records together.

Ordinary writes and tag purges use separate write paths:

```mermaid
flowchart LR
    FETCH["Completed fetch / delete / TTL update"] --> Q["In-RAM FIFO queue (bounded by queue=)"]
    Q -->|"batch every linger= (1 ms)"| WRITER["Background writer thread"]
    WRITER -->|"no WAL"| RDB["RocksDB memtables"]

    PURGE["hogan.invalidate(store, tag)"] --> PWRITER["Synchronous purge writer"]
    PWRITER -->|"no WAL, never waits behind saves"| RDB
```

A finished fetch whose save does not fit in `queue=` is not saved; it does not wait for room (`c_queue_full`, see [Queued writes](persistence.md#queued-writes)). A tag purge never waits behind a queue of body saves. It writes straight to `tag_gen` in RocksDB and publishes the new generation before returning `true`.

## Clean stops, crashes, and restarts

Ordinary writes skip RocksDB's write-ahead log (WAL). This was chosen so body bytes are written to disk once (in a blob file) instead of twice, which cuts SSD write amplification.

Even with a WAL, a crash or `kill -9` would lose URL purges, bans, deletes, and TTL updates sitting in Hogan's in-RAM write queue. Reopening that database could bring back deleted or banned content. Hogan avoids that risk with a marker file named `hogan.open`:

```mermaid
flowchart TD
    START["Child starts"] --> CHECK{"hogan.open exists?"}
    CHECK -->|"Yes (crash, kill -9, or timeout)"| WIPE["Rename store files to hogan-wiped.* and delete in background"]
    WIPE --> EMPTY["Open empty store (g_unclean_wipe=1)"]
    EMPTY --> SERVE["Vinyl opens client ports and serves"]

    CHECK -->|"No (previous stop was clean)"| RESTORE["Scan meta + fixed CFs synchronously to rebuild stubs"]
    RESTORE --> MARK["Write and fsync hogan.open before first write"]
    MARK --> SERVE

    SERVE --> STOP["Clean stop requested"]
    STOP --> DRAIN["Drain in-flight requests (hogan.stopping closes keep-alive)"]
    DRAIN --> FLUSH["Drain writer queue, flush all CFs, write hogan.closed"]
    FLUSH --> UNLINK["Remove hogan.open"]
```

Two operational consequences follow directly from this lifecycle:

1. **Drain connections during a stop.** When Vinyl stops, it closes listening sockets, then waits for active requests to finish. Open HTTP keep-alive connections can keep sending requests until Vinyl's manager kills the child after 60 seconds, leaving `hogan.open` behind and wiping the store. Adding `hogan.stopping()` in `vcl_deliver` and `vcl_synth` sends `Connection: close` so idle clients disconnect cleanly.
2. **Startup restores synchronously.** Hogan loads all stubs before Vinyl opens client ports, so no request or purge can race against a half-restored cache. Because restore reads only `meta` and `fixed` (never bodies), restore time scales with object count rather than gigabytes on disk. Set `startup_timeout` above your longest expected restore, or the manager will kill the start and wipe the store.

See [Persistence and restart](persistence.md).

## Capacity limits and disk reclamation

With `disk=` enabled (for example `disk=16G`), Hogan splits the disk target in half:

- **50% live data target:** When live stored bytes exceed half of `disk=`, new fetches evict older objects through Vinyl's LRU.
- **50% reclamation headroom:** RocksDB write tombstones first when deleting records. Space is only returned later when compaction and BlobDB garbage collection copy surviving bodies out of old blob files and delete the old files. To do this it needs space available to rewrite the files.

```mermaid
flowchart LR
    subgraph Target["disk= target (e.g. 16G)"]
        LIVE["Live objects target (up to 50%)"]
        HEADROOM["Reserve + dead blobs + compaction output (50%)"]
    end
```

`gc_cutoff=` controls what fraction of the oldest blob files RocksDB considers during a body compaction. Keeping it small avoids rewriting gigabytes of live bodies onto an already tight disk.

If physical disk use reaches `disk=`, Hogan pauses saving new objects while forced flushes and compactions free space. New misses stay in body RAM unsaved, and when RAM is full Hogan makes room by removing whichever idle object was used longest ago: an unsaved one leaves the cache, and a saved one keeps only its copy on disk. Ordinary allocations for objects Hogan manages do not let Vinyl's LRU remove objects for RAM (ESI data has a retry exception): it would evict old disk-only stubs that occupy zero bytes of body RAM, destroying saved cache entries without freeing memory.

See [Object and disk limits](storage-limits.md).

## Tag invalidation and freshness races

Every tagged store keeps **one global increasing counter** shared by backend fetches and tag purges.

- Before Vinyl contacts the origin, `hogan.begin_fetch()` reserves the next number from that counter as the **object ID**.
- When `hogan.invalidate(store, tag)` runs, it takes the next number from the same counter as the tag's **purge generation** and records `tag -> generation` in RocksDB's `tag_gen` column family.
- An object is stale if **any** of its tags has a purge generation greater than its object ID.

Reserving the object ID *before* contacting the origin catches mid-fetch purges even though Hogan does not know the response's tags yet:

```mermaid
sequenceDiagram
    participant Client
    participant Vinyl
    participant Hogan
    participant Origin

    Client->>Vinyl: GET /shirt (miss)
    Vinyl->>Hogan: vcl_backend_fetch -> hogan.begin_fetch("hogan")
    Hogan-->>Vinyl: Reserve object ID = 10
    Vinyl->>Origin: Fetch /shirt (slow, 500 ms)
    Note over Origin: Origin renders old price (£50)
    Note over Hogan: At 100 ms: PURGE product-123 -> tag_gen[product-123] = 11
    Origin-->>Vinyl: 200 OK (£50), X-Cache-Tags: product-123
    Vinyl->>Hogan: Publish object 10
    Note over Hogan: Check tags: 10 < 11 -> mark rejected
    Vinyl->>Hogan: vcl_deliver -> hogan.stale()
    Hogan-->>Vinyl: true (stale)
    Vinyl->>Origin: Restart and fetch fresh copy (ID = 12)
    Origin-->>Vinyl: 200 OK (£40), X-Cache-Tags: product-123
    Note over Hogan: Check tags: 12 > 11 -> fresh
    Vinyl-->>Client: 200 OK (£40)
```

Hogan needs `hogan.stale()` in both `vcl_hit` and `vcl_deliver`, plus a restart guard in `vcl_recv`:

- `vcl_hit` rejects cached objects invalidated before the request arrived.
- `vcl_deliver` catches purges that landed after `vcl_hit`, checks rejected misses and `304` responses, and checks the start of a disk body before headers.
- For `304 Not Modified`, Hogan checks the **old source object's** original tags too, so dropping or changing tags on a `304` cannot reuse an invalidated body.
- In `vcl_recv`, `if (req.restarts >= 4) { return (pass); }` breaks purge-storm loops so Vinyl passes the request to the origin instead of returning HTTP 503 after `max_restarts`.

### Fast tag checks without a RAM tag table

`tag_gen` on disk stores every purged tag's latest generation and is never trimmed, so a store can handle millions of distinct tags without unbounded RAM growth. To avoid reading RocksDB on every cache hit, Hogan puts a fixed-size **3-partition 64-bit upper-bound filter** in RAM (`tag_filter=32M` by default):

```mermaid
flowchart TD
    HIT["Hit on object (ID = 50,000, tag = product-123)"] --> FAST{"object ID > highest purge ever?"}
    FAST -->|"Yes"| FRESH["Fresh (skip filter and RocksDB)"]
    FAST -->|"No"| FILTER["Hash tag into 3 partitions, take min(b0, b1, b2)"]
    FILTER --> CMP{"min <= object ID?"}
    CMP -->|"Yes (no false negatives)"| FRESH
    CMP -->|"No (purged or 3-way collision)"| RDB["Exact point lookup in RocksDB tag_gen (with Bloom filters)"]
    RDB --> EXACT{"stored generation > object ID?"}
    EXACT -->|"Yes"| STALE["Stale -> restart"]
    EXACT -->|"No (collision only)"| FRESH
```

Why 64-bit integers instead of a 1-bit Bloom filter? A 1-bit Bloom filter only remembers whether a tag was *ever* purged, so every fresh refill of a once-purged tag would still hit RocksDB. Storing 64-bit generation numbers lets Hogan skip RocksDB whenever `min(b0, b1, b2) <= object ID`. Every real purge raises all three buckets, so `min` is never lower than the tag's true purge generation (zero false negatives).

### Background reaper and recovery

Because `tag_gen` on disk is never trimmed, freshness does not depend on deleting stale objects right away. Even so, leaving thousands of cold purged objects on disk wastes stub RAM and forces LRU to evict valid objects when `objects=` or `disk=` fills. Hogan therefore runs a best-effort **background reaper** (`reaper=on` by default with `tags=`) that scans `fixed` records after purges and removes stale entries ahead of capacity eviction.

If a purge write to RocksDB returns an error, Hogan cannot tell whether the batch committed. Rather than risk serving stale content, Hogan fences cached service and further purges, and leaves `hogan.open` on disk. A returned write error leaves the child running for deliberate recovery; an ordinary later crash still follows Vinyl's normal restart policy.

See [Tag invalidation](disk-tags.md).
