# Hogan

Hogan is a planned disk-backed stevedore for Vinyl Cache, with tag invalidation.

The first implementation will use C and RocksDB with BlobDB for object metadata and bodies. Evaluate memory overhead, restart behavior and storage performance before choosing additional storage engines.

The Vinyl adapter requires C storage interfaces. Defer Rust integration until the initial storage comparison establishes whether it is useful. Keep the storage design independent of the serving engine where practical.
