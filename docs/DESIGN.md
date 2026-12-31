# Design

## Goals

1. An acknowledged write survives a process crash. A synced write also survives a power loss.
2. After any crash, the database holds a prefix of the write history: no gaps and no partial batches.
3. Reads don't wait for writes, flushes or compactions.

## Why an LSM tree

A B-tree updates pages in place, so random writes turn into random disk writes. An LSM tree buffers writes in memory and only ever writes sorted files sequentially. The cost is that a key may exist in several files. Compaction limits how many, and Bloom filters avoid opening most of the files that don't hold the key.

## Data model

Each update gets a sequence number and is stored under an internal key:

```
user key | sequence (56 bits) | type (8 bits)
```

Internal keys sort by user key, then newest first. A read at sequence `S` finds the first entry for the key with a sequence at or below `S`. That one rule provides snapshots, consistent iterators and atomic batches. A delete writes a marker, because older versions may still exist in deeper files.

## Write path

1. Writers join a queue, and the one at the front becomes the leader.
2. The leader combines the waiting batches into one log record and appends it, syncing if any of them asked for it.
3. It inserts the entries into the memtable, then publishes them by advancing `last_sequence_`.

The lock is released during steps 2 and 3, so new writers can queue while the disk is busy. The slower the disk, the larger the groups.

When the memtable is full, it becomes immutable, a new one takes its place with a new log, and the background thread writes the old one to level 0. If level 0 holds too many tables, writers wait.

**The old log is synced before the switch.** Without that, a power loss could keep a synced write in the new log but lose earlier unsynced ones in the old log, which breaks goal 2.

## Memtable

A skip list with one writer and many readers. Readers take no lock: a node is completely built before a release store links it in, and readers follow links with acquire loads. Nodes are never removed, so there is no memory reclamation problem. An arena frees everything at once.

A balanced tree would need a lock for reads, because rebalancing moves nodes that a reader may be visiting.

## Files

**Log record:** `crc32c | length | payload`. The checksum covers the length too.

**Table:** `data blocks | Bloom filter | index | footer`. Every section has a checksum. Within a block, keys store only what differs from the previous key, and every 16th key is complete so that binary search works.

**Manifest:** the list of tables per level and the oldest log still needed. It is small, so each change writes a new copy, syncs it and renames it over the old one. RocksDB appends edits to a log instead, which scales to far more tables. Rewriting is simpler and is atomic by construction.

## Recovery

1. Load the manifest and open its tables.
2. Replay the remaining logs into new level-0 tables.
3. Save a manifest that no longer needs those logs, then create a new log.
4. Delete files that the manifest doesn't mention.

A crash can cut off the last record of the newest log. That record is dropped, since it was never acknowledged as synced. Damage anywhere else means that acknowledged data is gone, so opening fails with an error and does not continue silently. One case can't be told apart: a corrupted length field that points past the end of the newest log looks like a cut-off record.

The order in step 3 matters. If the new log existed first and a second crash followed, the old log with its cut-off tail would no longer be the newest, and would be reported as corrupt.

## Compaction

Level 0 is compacted when it has too many tables, and deeper levels when they exceed a size limit that grows tenfold per level. The level furthest over its limit goes first. The inputs are merged, and an entry is dropped when either:

- a newer version of the key is visible to every snapshot, or
- it is a delete marker visible to every snapshot, and no deeper level could hold the key.

Output files are only split between user keys. If versions of one key were spread over two files, a lookup, which opens one file per level, could miss the version it needs.

A long compaction checks regularly for a full memtable and flushes it first, so writers don't wait for the whole merge.

## Concurrency

| Thread | What it does |
|:--|:--|
| Writer at the front of the queue | Only one to touch the log and insert into the memtable |
| Background thread | Only one to change the set of tables and the manifest |
| Readers | Copy shared pointers under a short lock, then work without it |

A `Version` is an immutable list of tables. Changing it means building a new one and swapping the pointer. Tables are reference counted, and a replaced table deletes its file when the last reader lets go. Reclaiming files therefore needs no extra bookkeeping.

After a failed log write or background error, the database refuses further writes, because the state on disk is uncertain. Reads still work, and reopening recovers.

## Possible next steps

- Block compression
- Parallel compactions for ranges that don't overlap
- A limit on open files
- Fault injection in the file layer, to test power loss across all file types
