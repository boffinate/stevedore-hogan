# Hogan

Hogan is a persistent storage backend (a *stevedore*) for [Vinyl Cache](https://vinyl-cache.org/) and [Varnish Cache](https://www.varnish.org/) 9.1.1. It keeps hot responses in RAM and saves cacheable objects to RocksDB.

## Why Hogan?

- **Cut RAM costs:** Store tens or hundreds of gigabytes of pages on NVMe while keeping only hot bodies and small stubs (~500 bytes per disk-only object) in RAM.
- **Stay warm across restarts.** Clean restarts with the same storage format keep cached objects and bans. Upgrading from format 5 to 6 or rolling back starts with a [cold cache](docs/persistence.md#format-compatibility-and-multiple-stores).
- **Built-in persistent cache tagging:** Tag responses (such as `product-123`) and invalidate every older matching object across RAM and disk in milliseconds, without losing tags on restart.
- **Protect freshness.** Hogan rejects responses invalidated during a fetch and starts empty after a crash.
- **Built on Meta's battle-tested RocksDB:** Instead of a custom storage engine with its own on-disk edge cases, Hogan delegates files, checksums, and space reclamation to RocksDB, growing disk usage dynamically as your cache fills.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/readme-overview-dark.png">
  <img alt="Two charts. RAM as the cache grows: Vinyl reaches 19.3 GiB at 1 million cached objects, while Vinyl + Hogan uses 2.8 GiB at 4 million. Read latency at 1 million objects and 30,000 GET/s: Hogan's random reads, mostly from disk, have about 0.24 ms p99, and Vinyl and Hogan's repeat reads, from RAM, have about 0.10 ms p99." src="docs/images/readme-overview.png">
</picture>

*Released Hogan 0.6.0 on a dedicated Linux NVMe host, using 15,000-byte responses (Hogan configured with 512 MiB body RAM, 512 MiB RocksDB block cache, and native tags enabled). Random reads spread across all 1 million objects, so Hogan serves most of them from disk; repeat reads cycle through 20,000 hot objects that Hogan keeps in RAM. For full methodology, tag invalidation, restarts, and a comparison with Fellow, see [Hogan compared to alternatives](docs/comparison.md).*

## How it works

```mermaid
flowchart LR
    Client --> Vinyl["Vinyl Cache (RAM stubs and hot bodies)"]
    Vinyl <-->|"reload or save in background"| Hogan["Hogan + RocksDB (disk bodies and tag history)"]
    Vinyl -. "miss or refetch" .-> Origin
```

Vinyl keeps a hash table of cached URLs in RAM, and Hogan attaches a small stub to each entry. On a disk hit for a body larger than 1 MiB, Hogan can start sending verified pieces while it reads the rest. See [How Hogan works](docs/how-hogan-works.md) and [Sizing for large objects](docs/persistence.md#sizing-for-large-objects).

## Quick start

### 1. Install

Select your engine, system and architecture in the [signed package repository](https://packages.boffinate.com/vinyl-cache/#targets). Follow the repository setup instructions, including both signing keys for Varnish. Choose **Current** for updates or **9.1.1-r5** for these exact Hogan 0.6.0 packages.

| Engine | Debian 13 and Ubuntu 26.04 | Enterprise Linux 10 |
| --- | --- | --- |
| Vinyl Cache | `sudo apt-get install vinyl-stevedore-hogan` | `sudo dnf install vinyl-stevedore-hogan` |
| Varnish Cache | `sudo apt-get install varnish-stevedore-hogan` | `sudo dnf install varnish-stevedore-hogan` |

Upgrade Vinyl and its VMODs together because the packages require the exact engine build. Varnish uses Varnish Software's official engine and matches its strict ABI. If you installed `vinyl-vmod-hogan` from revision 4, remove that package before installing `vinyl-stevedore-hogan`.

For a source installation, [build both libraries](docs/building.md) against the exact engine source that will load them.

### 2. Run

Installation leaves the service's storage settings and VCL in place. Create the store directory for the cache worker before starting the service. Pick the command that matches your installation.

| Package and system | Create the store directory |
| --- | --- |
| Vinyl on all three systems | `sudo install -d -o vinyl -g vinyl /var/lib/hogan` |
| Official Varnish on Debian and Ubuntu | `sudo install -d -o vcache -g "$(id -gn vcache)" /var/lib/hogan` |
| Official Varnish on Enterprise Linux | `sudo install -d -o varnish -g "$(id -gn varnish)" /var/lib/hogan` |

Find `libhogan.so` with `dpkg -L PACKAGE` or `rpm -ql PACKAGE`, substituting the package name from step 1. In the service's `vinyld` or `varnishd` command, replace `-s malloc,256m` with the options below. Use the installed library path after `-E`. Add the VCL hooks in step 3 before restarting.

The example uses Vinyl on Debian or Ubuntu amd64. Official Varnish uses `/usr/lib/varnish/vmods/libhogan.so` on Debian and Ubuntu and `/usr/lib64/varnish/vmods/libhogan.so` on Enterprise Linux. For a source installation under `/opt/hogan`, use `-E /opt/hogan/lib/libhogan.so`.

```sh
-E /usr/lib/x86_64-linux-gnu/vinyl-cache/vmods/libhogan.so \
-s hogan=hogan,/var/lib/hogan,2G,objects=1000000,disk=16G
```

Here, the first `hogan` is the store name, the second selects the storage backend, `/var/lib/hogan` is the database directory (which must be writable by the cache user, such as `vinyl`), and `2G` sets the RAM limit for cached bodies and headers. `objects=1000000` bounds per-object RAM overhead, and `disk=16G` targets 16 GiB on disk (both are uncapped if omitted). The engine, Hogan stubs and RocksDB buffers need extra memory beyond `2G`. See [Memory sizing and disk reads](docs/memory.md).

### 3. Add the VCL hooks

Both packages install the VMOD on the engine's search path. Add the following hooks to your active VCL. If you built from source under `/opt/hogan`, replace the import below with `import hogan from "/opt/hogan/lib/libvmod_hogan.so";`.

Use these checks even if tags are disabled. If a read fails before headers, the hooks let the cache fetch a fresh copy. If a later piece fails during delivery, the transfer fails and the next request goes to the origin. See [Read failures](docs/memory.md#read-failures).

```vcl
import hogan;

sub vcl_deliver {
    # A rollback discards the checked first piece. Call after std.rollback()
    # and after changes to resp.status, ETag or Last-Modified.
    if (hogan.stale()) { return (restart); }
    if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
}

sub vcl_synth {
    if (hogan.stopping("hogan")) { set resp.http.Connection = "close"; }
}

sub vcl_backend_refresh {
    if (hogan.stale()) { return (retry); }
}
```

On startup, Hogan restores the store before the engine opens client ports. Restoring a million objects typically takes a few seconds on NVMe, but set `startup_timeout` and systemd's `TimeoutStartSec` and `TimeoutStopSec` generously (for example 600 seconds) so a slow start or clean stop is never killed and wiped. See [Persistence and restart](docs/persistence.md).

### 4. Optional: enable tag invalidation

Tags are disabled by default as they take a bit of configuration. To enable them, add `tags=X-Cache-Tags` to `-s hogan=...`, have your origin send that header (`X-Cache-Tags: product-123, catalogue`), preserve it on cached responses, and merge [vcl/hogan_tags.vcl](vcl/hogan_tags.vcl) into your VCL.

You then invalidate tags through the authorised `PURGE` route in `vcl/hogan_tags.vcl` (which calls `hogan.invalidate("hogan", req.http.X-Purge-Tag)`):

```sh
curl -X PURGE -H 'X-Purge-Tag: product-123' http://127.0.0.1/
```

See [Tag invalidation](docs/disk-tags.md) for the full setup, purge behavior, and recovery from an uncertain purge write.

## Common options

Append comma-separated options after the RAM size, for example:

```sh
-s hogan=hogan,/var/lib/hogan,2G,objects=1000000,disk=16G,tags=X-Cache-Tags
```

| Option | Default | What it controls |
|---|---|---|
| `objects=<count>` | No cap | Sets the target number of cached objects across RAM and disk, which bounds per-object RAM overhead. |
| `disk=<size>` | No cap | Sets the target disk space for the database directory. Half is used for live data and half leaves room for compaction and garbage collection. |
| `tags=<header>` | Disabled | Reads comma-separated invalidation tags from this response header, such as `tags=X-Cache-Tags`. |
| `memtable=<size>` | RAM ÷ 8 (`16M`–`256M`) | Sets the size of each RocksDB body write buffer, using memory outside the configured RAM size. |
| `blockcache=<size>` | `16M` | Sets the shared RocksDB cache for metadata, indexes, and Bloom filters. |

See [Storage options](docs/options.md) for all 18 options, defaults, and tuning details.

## Documentation

- **Learn:** [How Hogan works](docs/how-hogan-works.md) · [Hogan compared to alternatives](docs/comparison.md)
- **Operate:** [Building and installing](docs/building.md) · [Memory sizing and disk reads](docs/memory.md) · [Object and disk limits](docs/storage-limits.md) · [Persistence and restart](docs/persistence.md) · [Tag invalidation](docs/disk-tags.md)
- **Reference:** [Storage options](docs/options.md) · [VMOD reference](docs/vmod-reference.md) · [Monitoring (`vinylstat` `HOGAN.*`)](docs/monitoring.md) · [Documentation index](docs/README.md)

## Contributing and help

If you find a bug or have a question, [open an issue](https://github.com/boffinate/stevedore-hogan/issues) and include your Hogan and Vinyl revisions, storage options, relevant logs, and steps to reproduce.

To contribute, run the Docker test suites (`scripts/docker-test.sh` and `HOGAN_ASAN=1 scripts/docker-test.sh`) and check C formatting with `scripts/docker-format.sh`. See [Building and installing](docs/building.md) for the test setup.

## License

Hogan is licensed under the [Mozilla Public License 2.0](LICENSE) (`MPL-2.0`). Compiled `libhogan.so` binaries statically link RocksDB (dual-licensed under Apache 2.0 and GPLv2; distributed with Hogan under Apache 2.0), so include the upstream license notices copied into the build output's `licenses/` directory when distributing binaries.
