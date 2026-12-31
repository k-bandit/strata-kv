# StrataKV

An embedded, persistent key-value storage engine in C++20, built from scratch as a log-structured merge tree: the design behind LevelDB and RocksDB. The library has no third-party dependencies and runs on Linux, macOS and Windows.

```cpp
#include "strata/db.h"

auto db = strata::DB::open("my_data");
db->put("user:1", "Ada", {.sync = true});      // on disk when this returns

strata::WriteBatch batch;                      // all or nothing
batch.put("user:2", "Grace");
batch.del("user:1");
auto before = db->snapshot();
db->write(batch);

db->get("user:1");                             // std::nullopt
db->get("user:1", {before});                   // "Ada"

auto it = db->iterator();
for (it->seek("user:"); it->valid(); it->next()) { /* keys in order */ }
```

## Features

- **Durable:** write-ahead log with checksums, and recovery that restores an exact prefix of the writes
- **Concurrent:** readers never wait for disk writes, and simultaneous writers share one disk sync
- **Consistent:** atomic batches, snapshots and ordered iterators through multi-version storage
- **Fast lookups:** Bloom filters, a sharded LRU block cache and prefix-compressed blocks
- **Self-maintaining:** leveled compaction runs in the background

## How it works

```mermaid
flowchart LR
  W[write] --> L[Write-ahead log]
  L --> M[Memtable<br/>lock-free-read skip list]
  M -- full --> I[Immutable memtable]
  I -- flush --> L0[Level 0 tables]
  L0 -- compact --> L1[Level 1] -- compact --> L2[Levels 2-6]
  R[read] --> M
  R --> I
  R --> C[Bloom filters and block cache]
  C --> L0 & L1 & L2
```

[docs/DESIGN.md](docs/DESIGN.md) explains the file formats, the locking and the reasons behind the main decisions.

## Benchmarks

One million entries with 16-byte keys and 100-byte values, on a 4-core 2.1 GHz Xeon cloud VM with GCC 13. The data fits in the operating system's page cache, so reads measure the engine and not the disk.

| Workload | Threads | Ops/s | p50 | p99 |
|:--|--:|--:|--:|--:|
| Sequential write | 1 | 766,000 | 0.9 us | 6.4 us |
| Random write | 1 | 517,000 | 1.2 us | 6.8 us |
| Random read | 1 | 150,000 | 6.5 us | 17.1 us |
| Random read | 4 | 410,000 | 8.1 us | 37.6 us |
| Random read, missing key | 1 | 1,737,000 | 0.4 us | 6.6 us |
| Sequential scan | 1 | 3,783,000 | 0.1 us | 4.5 us |
| Synced write | 1 | 8,700 | 90.5 us | 284 us |
| Synced write | 16 | 35,800 | 424 us | 909 us |

- **Group commit:** with 16 threads, each device sync covers 8.3 writes on average, for 4.1x the single-thread throughput.
- **Bloom filters:** looking up a missing key is about 11x faster than reading one that exists.
- **Write amplification:** the random load wrote 3.5x its size to tables, plus 1x to the log.

These are single runs. Reproduce them with `./build/strata_bench`.

## Build and test

Needs CMake 3.20 and a C++20 compiler. GoogleTest is downloaded for the tests.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Add `-DSTRATA_SANITIZE=address,undefined` or `-DSTRATA_SANITIZE=thread` to build with sanitizers. There is also a small command-line client:

```sh
./build/strata_cli my_data put hello world
./build/strata_cli my_data scan
```

## Testing

| Test | What it shows |
|:--|:--|
| Randomized model test | Thousands of random operations, flushes, compactions and reopens always match a `std::map` |
| Log cut at every byte | Recovery always yields the first N batches, never a gap or half a batch |
| `SIGKILL` in a loop | A process killed while writing loses no acknowledged write (Linux and macOS) |
| Bit flips | A flipped bit in any byte of a table file is detected |
| Concurrent readers and writers | Readers never see half a batch; also run under ThreadSanitizer |

CI runs the tests on Linux, macOS and Windows, plus AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.

## Limitations

- Killing a process does not test a real power loss. The log-cutting test simulates that for the log only.
- One background thread does all flushes and compactions.
- Every table file stays open, and its index and Bloom filter stay in memory.
- Iterators only move forward, and blocks are not compressed beyond shared key prefixes.
- It is a learning project. For production use, choose RocksDB or LevelDB.

## License

[MIT](LICENSE)
