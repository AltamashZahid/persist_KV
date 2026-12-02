# PersistKV

[![CI](https://github.com/AltamashZahid/persist_KV/actions/workflows/ci.yml/badge.svg)](https://github.com/AltamashZahid/persist_KV/actions/workflows/ci.yml)

A crash-safe, thread-safe key-value storage engine in C++14. Data lives in a
disk-resident **B+Tree** of 4 KB pages, with **overflow pages** for values up to 1 MiB.
Every write goes through a **CRC32-checked write-ahead log** before it is acknowledged;
concurrent writers share fsyncs through **group commit**, and checkpoints run in the
background behind a **doublewrite buffer**. It needs nothing beyond the standard library
and builds with any C++14 compiler (tested with MinGW g++ 6.3, GCC, Clang and MSVC).

```cpp
pkv::DB db("mydb");
db.put("user:1", "alice");
std::string v;
db.get("user:1", &v);
db.scan("user:", "user:~", [](const std::string& k, const std::string& v) { return true; });

pkv::WriteBatch batch;              // all-or-nothing, one fsync
batch.put("acct:a", "90");
batch.put("acct:b", "110");
db.write(batch);
```

**Contents:** [Why](#why-this-project) ·
[Build and run](#build-and-run) · [Architecture](#architecture) ·
[Pages and indexing](#pages-and-the-b-tree-index) · [Overflow pages](#overflow-pages-values-up-to-1-mib) ·
[WAL and CRC32](#write-ahead-log-and-crc32) · [Batches and group commit](#atomic-batches-and-group-commit) ·
[Checkpoints](#checkpoints-and-the-doublewrite-buffer) · [Recovery](#crash-recovery) ·
[Concurrency](#concurrency-model) · [Testing and the crash fuzzer](#testing) ·
[**Benchmarks**](#benchmarks) · [Limitations](#limitations-and-next-steps)

## Why this project

Every database rests on a storage engine, and the engine has three jobs that pull
against each other: find data quickly, never lose a write it acknowledged, and let
many threads work at once. PersistKV is a from-scratch engine built to get all three
right together, on the same design as production engines (InnoDB's B+Tree, redo log,
doublewrite buffer and group commit; SQLite's overflow pages), small enough to read in
an afternoon. It is also the storage layer under
[PKQL](https://github.com/AltamashZahid/MY-PersistKV), an event-analytics query engine.

The project is measured and tested rather than asserted: crash safety is checked by
killing the engine at exact points and with a crash fuzzer (1,000 randomized crashes on
every CI push), and every performance number below says how it was measured.
**[GUIDE.md](GUIDE.md)** explains each concept from first principles (fsync, torn
writes, B+Tree splits, LSNs, steal/force, recovery) with interview questions.

## Build and run

```sh
mingw32-make          # Windows (MinGW); `make` on Linux/macOS
# or with CMake:
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build

./unit_tests          # 33 tests: model comparisons, overflow, batches, concurrency, read views
./crash_test          # 14 targeted crash points + 40 randomized crash runs
./crash_test fuzz 500 # 500 randomized crash runs
./bench 50000 DIR     # all benchmarks (DIR is wiped first)
./bench group DIR     # only the group commit comparison
./kvcli mydb          # interactive shell
```

CMake options: `-DPKV_SANITIZE=ON` (AddressSanitizer + UBSan), `-DPKV_TSAN=ON`
(ThreadSanitizer).

**Try it in the shell.** `kvcli` opens (and if needed, recovers) a database directory:

```
$ ./kvcli mydb
opened 'mydb' (0 keys)
pkv> put user:1 alice
OK
pkv> scan user:
  user:1 = alice
pkv> load 100000          # insert 100K generated keys
pkv> stats                # keys, tree height, pages, cache hits, WAL size, checkpoints
pkv> check                # verifies every B+Tree invariant
OK: all B+Tree invariants hold
```

To see recovery: `put` something, kill the window (no clean exit), and reopen. The
first line then reports the WAL records it replayed.

**From Python** (pybind11; the GIL is released inside the engine):

```sh
pip install .                       # compiles the engine + bindings into one module
python -m pytest python/tests -q    # 13 tests
```

```python
import persistkv

with persistkv.DB("mydb") as db:
    db.put(b"user:1", b"alice")
    db.get(b"user:1")                     # b"alice", or None
    db.scan_prefix(b"user:")              # [(key, value), ...] in key order
    db.multi_get([b"acct:a", b"acct:b"])  # one consistent state; None if missing
    batch = persistkv.WriteBatch()        # atomic, one fsync
    batch.put(b"acct:a", b"90")
    batch.put(b"acct:b", b"110")
    db.write(batch)
```

Errors raise `persistkv.Error` (with `persistkv.CorruptionError` as a subclass). On
Windows, `pip install` needs MSVC (Visual Studio Build Tools), the compiler Python is
built with. [GUIDE.md section 20](GUIDE.md#20-using-it-from-python) explains the binding.

## Architecture

```mermaid
flowchart TB
    API["DB API<br/>put · get · remove · scan · write(WriteBatch) · view()"]

    subgraph DBL["DB layer (src/db.cpp)"]
        GC["Group commit queue<br/>leader logs the whole group, one fsync"]
        RV["Readers<br/>shared tree lock"]
        CK["Checkpoint thread<br/>background"]
    end

    WAL["WAL (src/wal.cpp)<br/>CRC32 record per batch"]
    BT["B+Tree (src/btree.cpp)<br/>slotted pages, byte-sized nodes, overflow chains"]
    PG["Pager (src/pager.cpp)<br/>striped LRU page cache, free list, doublewrite"]
    FILE["File (src/file.cpp)<br/>positional I/O, fsync"]

    subgraph DISK["Files on disk"]
        LOGS[("wal-0.log<br/>wal-1.log")]
        DATA[("data.db<br/>4 KB pages")]
        DWB[("dwb.log")]
    end

    API --> GC
    API --> RV
    GC -->|"1 append + fsync"| WAL
    GC -->|"2 apply in memory"| BT
    RV --> BT
    BT --> PG
    CK -->|"snapshot dirty pages"| PG
    WAL --> FILE
    PG --> FILE
    FILE --> LOGS
    FILE --> DATA
    FILE --> DWB
```

| Component | Responsibility | Code |
|---|---|---|
| `DB` | public API, group commit, read views, recovery, checkpoint thread | [src/db.cpp](src/db.cpp) |
| `BTree` | byte-sized B+Tree nodes on slotted pages, overflow chains, range scans, integrity checker | [src/btree.cpp](src/btree.cpp) |
| `Pager` | striped LRU page cache, free list, meta page, 3-phase checkpoint, doublewrite recovery | [src/pager.cpp](src/pager.cpp) |
| `Wal` | batch records with LSN and CRC32, torn-tail truncation | [src/wal.cpp](src/wal.cpp) |
| `sync` | mutex, writer-preferring rwlock, condvar, thread (Win32 or std) | [src/sync.cpp](src/sync.cpp) |
| `File` | positional reads/writes, fsync (POSIX) / `_commit` (Windows) | [src/file.cpp](src/file.cpp) |

| File on disk | Purpose |
|---|---|
| `data.db` | Array of 4 KB pages. Page 0 is the meta page; the rest are leaf, internal, overflow or free pages. |
| `wal-0.log`, `wal-1.log` | Redo log, one record per committed batch. Two files so a running checkpoint can retire one while new commits go to the other. |
| `dwb.log` | Doublewrite buffer. Non-empty only while a checkpoint is being written. |

## Pages and the B+Tree index

`data.db` is an array of 4096-byte pages; page *N* starts at byte *N* × 4096. Every page
begins with a 16-byte header, and every page carries a checksum:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 B | CRC32 of bytes 4..4095 (verified on every read from disk) |
| 4 | 1 B | type: 1 meta, 2 leaf, 3 internal, 4 free, 5 overflow |
| 6 | 2 B | number of keys (tree page) or bytes used (overflow page) |
| 8 | 4 B | next page: leaf right-sibling, overflow chain, or free-list link |

**Page 0 (meta):** magic `PKVDB01`, root page, page count, free-list head,
`checkpoint_lsn` (every WAL record at or below it is already in the file) and the key
count. Because page 0 is never a tree page, page id 0 doubles as "no page".

**Tree pages are slotted.** A slot array of 2-byte offsets follows the header, sorted
by key, so a lookup binary-searches the slots and compares keys straight from the page
bytes, without decoding the node:

```
leaf page      [header 16 B][slot 0][slot 1]...[slot n-1]   ...free...   [entry][entry]...
                               │        └──────────────────────────────────────┐
                               └─► entry = [klen u16][key bytes][value cell]   │
                                                                               ▼
internal page  [header 16 B][child 0..n  u32 each][slot 0..n-1]  ...  [klen u16][key]...
```

```mermaid
flowchart TB
    R["internal (root)<br/>[ key30 | key60 ]"]
    I1["leaf<br/>key10 key20"]
    I2["leaf<br/>key30 key40 key50"]
    I3["leaf<br/>key60 photo:7"]
    O1["overflow page 812<br/>4080 B"]
    O2["overflow page 813<br/>4080 B"]
    O3["... page 836<br/>last 2080 B"]
    R -->|"keys < key30"| I1
    R -->|"key30 to key60"| I2
    R -->|"keys >= key60"| I3
    I1 -.->|"next leaf"| I2
    I2 -.->|"next leaf"| I3
    I3 -->|"photo:7 cell = 1, 100000 B, page 812"| O1
    O1 --> O2 --> O3
```

- **B+Tree:** internal nodes only route (child *i* holds keys in [key *i*−1, key *i*));
  values live only in leaves, and leaves are linked left to right, so a range scan
  descends once (O(log n)) and then walks the leaf chain.
- **Nodes are sized in bytes, not entries.** A node splits when its body exceeds 4080
  bytes and merges with or borrows from a sibling below 1020 bytes (25%). Small entries
  pack hundreds per page. A `static_assert` caps the largest entry at half a page, which
  guarantees every split and redistribution produces two valid nodes.
- **One path for every change.** `put`, `remove` and updates all go through one
  descend-modify-fix routine; each parent checks its child for both overflow and
  underflow on the way up, because with variable-size keys any change can push a node
  either way.
- **Fast paths:** a put that fits changes only its leaf, rebuilt from byte ranges of the
  cached page. A put-only `WriteBatch` is applied in key order: each run of keys that
  lands in one leaf is merged with a single page rebuild, and appends leave 10%
  headroom. `multiGetRaw` serves sorted keys in one leaf without new descents, and
  `getRaw` / `scanRaw` / `scanRawReverse` hand out bytes straight from the cached page.
- **Integrity checker** (`checkIntegrity()`, kvcli `check`): sorted keys, separator
  bounds, fill limits, equal leaf depth, leaf chain order, key count, overflow chain
  lengths, and that every page is used exactly once or is free.

## Overflow pages (values up to 1 MiB)

A value up to 512 bytes is stored inline in the leaf: `[0][length u16][bytes]`. A larger
value (up to 1 MiB) goes into a linked chain of overflow pages holding 4080 bytes of data
each, and the leaf keeps a 9-byte reference: `[1][total length u32][first page u32]`.

- The chain is written **back to front**, so each page already knows its successor's id.
- Reads follow the `next` links and concatenate. Overwriting or deleting the value walks
  the chain and pushes every page onto the **free list** (linked through the pages' own
  `next` fields from the meta page); new allocations reuse free pages before growing
  the file.
- Keeping big values out of line keeps leaves dense (a reference costs as much as a tiny
  value) and keeps every entry under half a page, which the split guarantee relies on.
  It is the same idea as SQLite overflow pages and PostgreSQL TOAST.

## Write-ahead log and CRC32

**The rule:** a change is applied nowhere until its log record is durable. One record
per committed batch:

```
[crc32 u32][len u32][lsn u64][count u32]  count × ( [op u8][klen u16][vlen u32][key][value] )
           └──────────── the CRC covers everything after the crc field ────────────┘
```

- **LSN** (log sequence number) increases by one per record. The meta page stores
  `checkpoint_lsn`; recovery skips records at or below it.
- **Logical logging:** records describe operations (`PUT key=value`), not page bytes, so
  they are small and replay is idempotent. Replay needs a structurally valid tree, which
  the doublewrite buffer guarantees.
- **CRC32** (IEEE polynomial, slicing-by-8 implementation) protects three things: every
  WAL record, every data page, and the whole doublewrite file. On replay, the first
  record that is short or fails its CRC ends the log: it is a torn tail from a crash
  mid-append, was never acknowledged, and is truncated. A page that fails its CRC
  raises `CorruptionError` instead of returning bad data.
- `sync_writes = true` (default) fsyncs before acknowledging, which survives power loss;
  `false` survives a process crash but not power loss.

## Atomic batches and group commit

**Atomic batches.** A `WriteBatch` is serialized as one WAL record with one CRC. A crash
that tears the record makes the CRC fail, and the whole batch is discarded; an intact
record is replayed whole. In memory the batch is applied under the exclusive tree lock,
so readers never see half of it.

**Group commit.** An fsync costs about a millisecond on an NVMe SSD no matter how much it
flushes, so one fsync per write caps a database near 1,000 durable writes per second.
Group commit shares one fsync among every writer that is waiting:

```mermaid
sequenceDiagram
    participant A as Writer A
    participant B as Writer B
    participant C as Writer C
    participant Q as Commit queue
    participant W as WAL file
    participant T as B+Tree
    A->>Q: enqueue batch (front of queue, becomes leader)
    B->>Q: enqueue batch, sleep
    C->>Q: enqueue batch, sleep
    Note over A,Q: leader takes every queued batch, up to 4 MB
    A->>W: append records A, B, C
    A->>W: ONE fsync
    A->>T: apply A, B, C under the exclusive tree lock
    A-->>B: done, wake up
    A-->>C: done, wake up
    Note over B,C: B and C return; their writes are durable.<br/>The next writer in line leads the next group.
```

1. Each writer pushes itself onto the queue and sleeps until it reaches the front or a
   leader has committed its batch.
2. The writer at the front (the **leader**) takes every queued batch, appends them all,
   calls fsync once, applies them to the tree, marks them done and wakes everyone.
3. Durability is unchanged: no writer returns before the fsync that covers its record.

Errors reach every writer of the group (the leader stores the exception in each
follower's slot), and a failed apply puts the DB in a failed state, as below. The design
follows LevelDB's `DBImpl::Write`. `Options::group_commit = false` makes each leader
commit only its own batch, which is the baseline in the [benchmark](#group-commit-the-headline-result).

## Checkpoints and the doublewrite buffer

Dirty pages stay in the cache until a checkpoint writes them to `data.db`, after which
the log can be emptied. A checkpoint starts when the WAL reaches 32 MB or 8,192 pages
are dirty (writers wait at 2× that, which bounds memory). It runs on a background thread
in three phases:

1. **Snapshot** (holding the WAL and tree locks for milliseconds): copy the dirty pages
   and the meta page, mark them clean but **pinned**, fsync the active WAL, and switch
   new appends to the other WAL file.
2. **Write** (no tree lock; reads and writes continue): write all pages to `dwb.log` as
   one blob with one CRC and fsync; then write them in place in `data.db` and fsync.
3. **Finish:** truncate `dwb.log`, empty the retired WAL file, unpin the pages.

At every instant one complete copy exists: the old pages in `data.db` or the new ones in
`dwb.log`. That protects against **torn pages** (a power cut halfway through a 4 KB
write), which a logical WAL cannot repair by itself. Pinning stops a reader from evicting
a just-snapshotted page and reloading the stale copy from disk before phase 2 writes it.

## Crash recovery

Recovery runs every time the database opens:

```mermaid
flowchart TD
    S([open]) --> D{"dwb.log complete<br/>and CRC valid?"}
    D -->|yes| R["copy its pages into data.db,<br/>fsync, truncate dwb.log<br/>(repairs torn pages)"]
    D -->|"no / empty"| X["discard it:<br/>data.db was never touched"]
    R --> M["load page 0, check CRC and magic"]
    X --> M
    M --> L["read wal-0.log and wal-1.log,<br/>stop at the first short or bad-CRC record,<br/>truncate the torn tail"]
    L --> O["sort records by LSN"]
    O --> P["redo every record with<br/>LSN > checkpoint_lsn"]
    P --> C["checkpoint, then empty both logs"]
    C --> E([ready])
```

| Crash during / after | State on disk | Recovery result |
|---|---|---|
| mid WAL append | half a record at the log's end | CRC fails, tail truncated; that write was never acknowledged |
| WAL fsync, before apply | record durable | replayed: the in-flight write appears (allowed) |
| doublewrite fsync | `dwb.log` complete, `data.db` old | `dwb.log` copied into `data.db` |
| mid in-place page write | a torn page in `data.db` | the doublewrite copy overwrites it |
| data fsync, before the log reset | `data.db` new, old log not emptied | its records are ≤ `checkpoint_lsn`, so skipped |
| during recovery itself | partly repaired | recovery is idempotent and simply runs again |

There is no undo pass: dirty pages reach disk only inside checkpoints taken between
commits (no-steal), so `data.db` never holds a half-applied change, and the log provides
redo (no-force). If applying a change fails midway (an I/O error, a checksum failure),
the DB enters a **failed state**: every later call throws and nothing more is written,
so the half-modified in-memory tree is never persisted; reopening recovers from the WAL.

## Concurrency model

| Lock | Type | Protects | Held by |
|---|---|---|---|
| `ckpt_run_mu_` | mutex | one checkpoint at a time | the checkpoint |
| `wal_mu_` | mutex | active WAL, LSN counter, log rotation | group-commit leader (append + fsync + apply), checkpoint snapshot |
| `tree_mu_` | reader-writer | B+Tree pages and meta page | reads and `view()`: **shared**. Applying a group, checkpoint snapshot: **exclusive**, in memory only |
| cache shard locks | mutex × up to 16 | one stripe of the page cache | every page access; disk reads on a miss happen outside the lock |
| `commit_mu_` + condvar | mutex | the writer queue | every writer, briefly |

- **Lock order:** `ckpt_run_mu_ → wal_mu_ → tree_mu_ → cache shard`. Every path takes
  locks in this order, so no cycle of waiting threads (deadlock) can form.
- **What runs in parallel:** readers with readers, always; readers with a leader's fsync
  (the leader holds only `wal_mu_` while it fsyncs); reads and writes with a
  checkpoint's disk I/O. Writers do not apply side by side, but they share fsyncs.
- **Writer-preferring rwlock:** glibc's default rwlock prefers readers, so a stream of
  readers can starve writers. PersistKV's own `SharedMutex` lets waiting writers go
  first. Consequence: a thread must never take the shared lock twice (a writer queued in
  between would deadlock it), so `scan` and `view` callbacks must not call back into the
  DB.
- **Consistent multi-key reads:** separate `get`s can straddle a batch and see a state
  that never existed (A + B = 1100 during a transfer that keeps it at 1000). `view()`
  holds the shared lock once for a group of reads:
  ```cpp
  db.view([&](pkv::ReadView& v) {
    std::string a, b;
    v.get("A", &a);
    v.get("B", &b);   // a + b always reflects whole batches
  });
  ```
  Writers wait while a view is open, so views should be short
  ([GUIDE.md](GUIDE.md#read-views-consistent-multi-key-reads) covers the trade-off).
- **Portable threads:** MinGW g++ 6.3 has no `std::thread`/`std::mutex`, so `sync.h`
  wraps Windows SRW locks and condition variables, and uses the standard library
  elsewhere. On Windows, reads use positional `ReadFile` on a pool of handles so
  parallel cache misses do not serialize.

## Testing

| Test | What it proves |
|---|---|
| Model tests | 30K–75K random operations compared against `std::map`, with full integrity checks along the way and a tiny cache that forces evictions |
| Overflow and sizing | values at every size boundary up to 1 MiB; chains freed and reused; dense packing |
| Batches | atomic commit; a batch torn mid-record is discarded entirely |
| Concurrency | 4 writers + 4 readers with constant background checkpoints; readers verify they never see a torn value; recovery afterwards |
| Group commit | concurrent writers share fsyncs; with `group_commit = false` every commit gets its own |
| Read views | 2 writers move units between A and B in batches while 4 readers check A + B == 1000 in every `view()` (millions of views, 0 inconsistent; two separate `get`s see thousands of wrong sums) |
| Crash: targeted | the engine is killed at 14 exact points; recovery must reproduce exactly the acknowledged operations |
| Crash: fuzzer | 500 randomized crashes per CI job, half of them crashed again during recovery (below) |
| Sanitizers | ASan + UBSan and ThreadSanitizer on every CI push |
| Python | 13 pytest tests for the bindings |

### The crash fuzzer

**Fault injection.** Named failpoints are compiled into the engine at the moments that
matter: `wal.torn` (writes half a WAL record, then dies), `db.after_wal` (log durable,
tree not yet updated), `ckpt.after_dwb`, `ckpt.torn_page` (writes half a data page, then
dies), `ckpt.after_data` and `ckpt.before_wal_reset`. When an armed failpoint is reached,
the process calls `_Exit` immediately, like `kill -9`: no destructors, no flushing, the
files left exactly as a crash leaves them.

**One fuzz run** ([tests/crash_test.cpp](tests/crash_test.cpp)):

1. The parent generates a random 800-step workload from a seed: single puts and deletes
   over 400 keys, one step in five an atomic batch of 2–4 operations, one value in
   twenty 600–6,600 bytes (overflow chains). Checkpoints are forced every few KB so
   checkpoint failpoints really fire.
2. It starts **itself as a child process** with the special failpoint `any` armed to fire
   at hit number *k*, where *k* is random in [1, 1.1 × the hits a full run makes] (a dry
   run counts them; the extra 10% lets some runs finish without crashing). The child
   runs the workload with fsync on, appending each acknowledged step to an `ack` file.
3. Every **second run crashes again during recovery**: a second child opens the database
   with a failpoint armed at hit 1–8, so recovery itself is interrupted.
4. The parent recovers and checks: the tree passes the full integrity check, and its
   contents equal the model after every acknowledged step, optionally plus the single
   in-flight step. Batches must appear entirely or not at all.

**In CI.** Every push runs `ctest` on four configurations (Linux GCC + ASan/UBSan, Linux
Clang, Linux Clang + TSan, Windows MSVC), which includes the 14 targeted crashes and 40
fuzz runs, plus `crash_test fuzz 500 <run number>` on the two Linux jobs without TSan:
**1,000 randomized crashes per push**, seeded by the CI run number, so every push tests
new crash points. A failure prints the seed and crash point, so it reproduces exactly.
A local 500-run fuzz on Windows printed:

```
[PASS] fuzz: 500 runs, 443 crashed mid-workload, 209 crashed again during recovery, 0 failed
```

**What it found:** a Windows-only harness bug (MSVC's `atol` clamps seeds above 2³¹, so
a child ran a different workload than its parent verified) and the MinGW C runtime
expanding `*` in child arguments, which made children spawn children (fixed by
renaming the wildcard failpoint and guarding child mode). The engine itself passed.

**Honest limitation:** killing a process does not discard the OS page cache, so these
tests prove the recovery logic (ordering, torn-write detection, replay), not physical
power loss. That needs tools like Linux `dm-log-writes` or cutting power to a VM.

## Benchmarks

### Setup

| | |
|---|---|
| CPU | Intel Core i5-13500H (12 cores: 4 performance + 8 efficiency, 16 threads) |
| RAM | 16 GB |
| Disk | Samsung NVMe SSD, 512 GB (MZVL4512HBLU) |
| OS | Windows 11; fsync is `_commit` (`FlushFileBuffers`) |
| Compiler | MinGW g++ 6.3, `-O2`, C++14 |
| Method | median of 3 runs; scratch directory outside synced folders (OneDrive); group commit measured December 2026 with ordinary background applications running |

Reproduce with `./bench group DIR` (group commit only) or `./bench 50000 DIR`
(everything). Source: [tools/bench.cpp](tools/bench.cpp).

### Group commit: the headline result

**Workload.** Each configuration starts from an empty database and performs 3,200
durable `put`s of 100-byte values, split evenly across the threads. Durable means
`sync_writes = true`: a put returns only after an fsync covers its WAL record. Every put
is timed individually, from the call until it returns, so latency includes waiting in
the commit queue.

**Baseline: fsync per write.** The same benchmark with `Options::group_commit = false`:
same threads, same queue, but each leader logs only its own record, so every write pays
its own fsync (3,200 fsyncs).

**Throughput** (median of 3 runs; per-run values in brackets):

| Threads | Group commit off (ops/s) | Group commit on (ops/s) | fsyncs (on) | Writes per fsync | On vs off | On vs 1 thread, off |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 968 | 983 | 3,200 | 1.0 | 1.0× | 1.0× |
| 2 | 962 | 1,382 | 2,284 | 1.4 | 1.4× | 1.4× |
| 4 | 916 | 2,224 | 1,320 | 2.4 | 2.4× | 2.3× |
| 8 | 900 | 3,555 | 720 | 4.4 | 4.0× | 3.7× |
| **16** | **869** [780 / 869 / 873] | **6,690** [4,821 / 6,690 / 7,630] | **364** | **8.8** | **7.7×** | **6.9×** |
| 32 | 765 | 8,917 | 188 | 17.0 | 11.7× | 9.2× |

**Latency** of a single durable put, in microseconds (median of 3 runs):

| Threads | Off: p50 | Off: p90 | Off: p99 | Off: max | On: p50 | On: p90 | On: p99 | On: max |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 945 | 1,352 | 3,272 | 22,146 | 912 | 1,280 | 3,727 | 13,899 |
| 4 | 3,813 | 5,878 | 11,694 | 21,437 | 1,705 | 2,518 | 6,205 | 14,153 |
| 8 | 8,246 | 11,297 | 19,195 | 34,844 | 1,963 | 3,006 | 8,375 | 13,470 |
| **16** | **17,727** | **23,545** | **28,560** | **31,245** | **2,075** | **3,111** | **6,131** | **12,863** |
| 32 | 41,542 | 51,593 | 71,902 | 74,846 | 3,434 | 4,434 | 7,345 | 7,949 |

**What the numbers say:**

- **The baseline is flat at the fsync rate.** Without group commit, throughput stays near
  1,000 writes/s however many threads write, because every write still needs its own
  fsync (~1 ms) and they happen one after another. It even drops with more threads
  (968 → 765) from queue hand-offs and context switches. Latency grows linearly: at
  16 threads a write waits for ~16 fsyncs ahead of it (p50 17.7 ms).
- **Group commit turns waiting into sharing.** With 16 threads, 3,200 writes needed only
  364 fsyncs, **8.8 writes per fsync**, giving **6.9× the single-thread throughput and
  7.7× the same 16 threads without group commit**. The resume claim of "4×" is the
  conservative figure: the worst 16-thread run (4,821/s) was still 4.6× the best
  single-thread run (1,058/s).
- **Latency stays near two fsyncs.** A writer waits at most for the group already
  fsyncing plus its own group's fsync, so the 16-thread median is 2.1 ms instead of
  17.7 ms (8.5× lower), and p99 is 4.7× lower.
- **Why not 16× with 16 threads?** While one group fsyncs, the other writers queue up and
  form the next group, so a group settles at about half the threads (8.8 at 16, 17.0 at
  32). The leader also serializes the append and the in-memory apply, and a bigger
  group's fsync takes a little longer. Pipelining (appending the next group while the
  current one fsyncs) would push it further.
- **Variance:** durable-write numbers depend on the SSD's flush latency and swing about
  ±20% between runs (16 threads: 4,821 to 7,630 ops/s), which is why every table reports
  medians with the raw runs where it matters.

### Other workloads

50K keys with 100-byte values (all data fits in the 16 MB page cache), median of 3 runs
on an idle machine (October 2026):

| Workload | Throughput |
|---|---|
| random get | 228,000 ops/s |
| range scan, 100 keys each | 19,500 scans/s |
| random put, no fsync per op | 92,400 ops/s |
| random delete | 30,500 ops/s |
| durable put, 1 thread (fsync per write) | 1,440 ops/s |
| durable put, `WriteBatch` of 100 (one fsync per batch) | 85,200 ops/s |

These are CPU-bound and sensitive to other load: rerun in December 2026 with background
applications using about 40% of the CPU, the medians were roughly half (random get
128,000 ops/s, put 37,300, delete 22,300, `WriteBatch` 31,700). The group commit
results above are bound by fsync latency rather than CPU, and their per-run values are
shown. Measure on an idle machine for comparable numbers.

A `WriteBatch` is the other way to amortize fsyncs: one caller groups its own writes
(atomic), where group commit groups different callers' commits (not atomic together).
They combine: each batch is one record, and many records share an fsync. With 200K keys
the data outgrows the cache and gets, puts and deletes read from disk; the integrity
check passes after every run.

## Limitations and next steps

- Writers are serialized through the tree lock. Per-node latching ("latch crabbing")
  would let writers on different subtrees run in parallel.
- No multi-version reads: a long `scan` or `view` holds the shared lock and delays
  writers. MVCC snapshots (versions tagged with LSNs) would remove that.
- No prefix compression in internal nodes, and no compression of values.
- Little-endian only, and on Linux no directory fsync after creating files.
