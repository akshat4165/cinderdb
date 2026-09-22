# cinderdb

[![ci](https://github.com/akshat4165/cinderdb/actions/workflows/ci.yml/badge.svg)](https://github.com/akshat4165/cinderdb/actions/workflows/ci.yml)

An embedded key-value storage engine in C11 that keeps your data intact when the process is killed. It is a log-structured merge tree, the design behind LevelDB and RocksDB, written from scratch with no dependencies.

- **Crash safe.** Every write goes to a checksummed log first. Recovery restores a consistent prefix of whole batches.
- **Atomic batches and snapshots.** Readers get a frozen view and are never blocked by writers.
- **Group commit.** Concurrent durable writes share one `fsync`.
- **Fast reads.** Bloom filters answer most lookups of missing keys without touching a data block.
- **Corruption is reported, never returned.** Every block on disk carries a CRC-32C.

![A bulk load is killed with kill -9; the database reopens with its data intact](docs/crash.png)

## Where it fits

| Use case | Why this design suits it |
|---|---|
| **Event and metrics ingestion** on a device or edge node | Writes are sequential appends, so sustained ingest is cheap. Keys like `sensor:42:<timestamp>` make time-range queries a simple scan. |
| **Local state for a service**: job queues, sessions, offline caches | Embedded, so there is no server to run. An acknowledged synced write survives a crash. |
| **The storage layer under a database or message broker** | Ordered iteration, atomic batches and snapshots are what an index or transaction layer is built on. |
| **Consistent backups of live data** | A snapshot can be scanned in full while writes continue. |

## Quick start

```sh
make                                      # needs only a C compiler
build/cinder /tmp/shop put user:1 Ada
build/cinder /tmp/shop get user:1
build/cinder /tmp/shop scan user:         # ordered, from this key onwards
```

As a library, link `build/libcinder.a` and include [`cinder.h`](include/cinder.h):

```c
#include "cinder.h"
#include <stdio.h>

int main(void) {
    cdb *db;
    if (cdb_open("/tmp/bank.db", NULL, &db) != CDB_OK) return 1;

    /* Move money: both writes happen, or neither does. */
    cdb_batch *b = cdb_batch_new();
    cdb_batch_put(b, "alice", 5, "70", 2);
    cdb_batch_put(b, "bob", 3, "130", 3);
    cdb_write(db, b, true); /* true: on disk before returning */
    cdb_batch_free(b);

    cdb_iter *it = cdb_iter_new(db, NULL);
    for (cdb_iter_first(it); cdb_iter_valid(it); cdb_iter_next(it)) {
        size_t kn, vn;
        const char *k = cdb_iter_key(it, &kn), *v = cdb_iter_value(it, &vn);
        printf("%.*s = %.*s\n", (int)kn, k, (int)vn, v);
    }
    cdb_status st = cdb_iter_status(it); /* end of data, or a read error? */
    cdb_iter_free(it);
    cdb_close(db);
    return st != CDB_OK;
}
```

## How it works

```mermaid
flowchart LR
    W[Writers] --> Q[Group commit queue]
    Q -->|1. append, fsync| L[(Write-ahead log)]
    Q -->|2. insert| M[Memtable<br/>skip list]
    M -->|full| I[Immutable memtable]
    I -->|flush| L0[(Level 0)]
    L0 -->|compact| L1[(Level 1)]
    L1 -->|compact| L2[(Levels 2 to 6<br/>each 10x larger)]
    R[Readers] -.-> M
    R -.-> I
    R -.-> L0
    R -.-> L1
    R -.-> L2
```

| File | Responsibility |
|---|---|
| [`wal.c`](src/wal.c) | Log records and replay, including torn tails |
| [`memtable.c`](src/memtable.c) | Arena-backed skip list: one writer, lock-free readers |
| [`table.c`](src/table.c) | Sorted files: prefix-compressed blocks, index, bloom filter |
| [`version.c`](src/version.c) | Which tables exist, the atomically replaced manifest, merge iterators |
| [`compact.c`](src/compact.c) | Background flush and leveled compaction |
| [`db.c`](src/db.c) | Recovery, group commit, point reads |
| [`dbiter.c`](src/dbiter.c) | Snapshot-consistent iteration |

Some decisions worth reading the code for:

- **Multi-version keys.** Each entry is stored as `key + sequence number`, newest first. A snapshot is just a number, and a read is one seek to the newest version at or below it.
- **Immutable versions.** Compaction never edits the list of tables. It publishes a new one, and readers holding the old one keep its files alive by reference count.
- **Failed `fsync` is final.** The kernel may discard dirty pages after a failed sync, so a retry can succeed without the data being on disk. The database refuses further writes instead.
- **When a delete can be forgotten.** A tombstone is dropped only if no snapshot needs it and no deeper level can still hold the key. Otherwise old data would reappear.

## Testing

![Test suite output](docs/tests.png)

| Test | What it proves |
|---|---|
| `kill9` | A child process is killed with `SIGKILL` at 25 random moments. Every acknowledged write survives, and nothing appears out of order. |
| `torn_log` | The log is cut at **every byte**, then damaged at every byte. Recovery always yields whole batches, in order. |
| `table_bitflips` | One bit in every byte of a table is flipped in turn. A scan is either complete or reports corruption; every flip outside 4 padding bytes is detected. |
| `model` | 60,000 random operations are compared with a plain array, through snapshots, compactions and reopens. |
| `concurrent_invariant` | Four writers transfer money while three auditors check that the total never changes. |

CI runs these on Linux (gcc and clang) and macOS, plus AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.

## Performance

![Benchmark output](docs/bench.png)

One run of `make bench` on an Apple M2 laptop. On macOS, plain `fsync` does not flush the drive's own cache. Set `full_fsync` in the options for power-loss durability there, at a large cost in synced write speed.

## Limits

- One process at a time, enforced with a lock file.
- Iterators only move forward.
- Values are not compressed.
- `SIGKILL` tests cover process crashes. Power loss is simulated by damaging files, not by cutting power.

Terminal images on this page are rendered from captured output of real runs.

## License

[MIT](LICENSE)
