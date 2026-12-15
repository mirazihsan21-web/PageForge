

https://github.com/user-attachments/assets/13d64374-97de-4ab3-9bc9-2eabbe2e30de

# PageForge

**A Redis-compatible cache for Windows that compresses instead of forgetting, built on a user-space virtual memory manager that runs on real CPU page faults.**

![Platform](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011-0F6CBD)
![Language](https://img.shields.io/badge/C%2B%2B-17-0F6CBD)
![Protocol](https://img.shields.io/badge/protocol-Redis%20RESP2%20%2F%20RESP3-8764B8)
![License](https://img.shields.io/badge/license-MIT-107C10)

![The Cache tab of the dashboard](docs/img/cache.png)

**[▶ Watch the demo video](https://github.com/mirazihsan21-web/PageForge/releases/download/v1.0.0/PageForge-demo.mp4)** (3½ minutes): the cache surviving memory pressure, real page faults step by step, threads and race conditions, classic OS results, and the Redis comparison.

## Table of contents

- [Overview](#overview)
- [Features](#features)
- [Getting started](#getting-started)
- [Usage](#usage)
- [How it works](#how-it-works)
- [Performance](#performance)
- [Testing](#testing)
- [Project structure](#project-structure)
- [Documentation](#documentation)
- [Limitations](#limitations)
- [Related work](#related-work)
- [License](#license)

## Overview

When a cache runs out of memory it has to throw data away. PageForge does not. `pfcache` speaks the Redis protocol, so existing Redis clients work with it unchanged (`redis-cli`, redis-py, node-redis, StackExchange.Redis…). With plenty of free RAM it is an ordinary in-memory cache. When other programs need the RAM, it compresses the values nobody is reading (LZ4) and keeps **every key**. Given the same 40 MB limit as real Redis, it kept **2.6 times as many keys** of JSON-like data.

Underneath is `pf::Memory`, a compressed-memory library that any C++ program can use, and below that a pager written from scratch: it reserves memory with `VirtualAlloc`, catches the CPU's page faults with a vectored exception handler, and moves pages between RAM and an LZ4-compressed store. A live dashboard shows all of it at work, including classic operating-systems results such as Belady's anomaly, reproduced on real hardware faults rather than in a simulation.

PageForge was built as a CSE323 (Operating Systems) course project.

## Features

**Cache server (`pfcache`)**
- Drop-in Redis protocol (RESP2 and RESP3): strings, hashes, expiry, pipelining, `MULTI`/`EXEC` transactions and `AUTH`
- Meets other programs' memory pressure by compressing cold values, never by dropping keys; only a limit you set (`--maxmemory`) evicts, least-recently-used first
- I/O completion port networking: a few worker threads serve thousands of connections
- Crash-safe snapshots (`--snapshot`) and a Windows service with automatic restart

**Memory manager**
- User-space paging on real CPU page faults (vectored exception handler, `VirtualAlloc` / `VirtualProtect` / `VirtualFree`)
- Page replacement with Clock (software reference bits), FIFO and Random, with OPT as an offline bound
- Safe concurrent eviction: a kswapd-style scanner thread and a pool of compressor threads joined by a semaphore bounded buffer
- Optimizations measured one by one: batched eviction and prefetching (fault-around)

**Dashboard and lab**
- Live view of the cache: RAM over time, state, a command console, load and verify tools, and a button that takes RAM away
- Six lab screens on real page faults: live paging, a policy race, Belady's anomaly, a sabotage mode that shows lost writes from a real race condition, benchmarks with a thrashing advisor, and replay of recorded runs

## Getting started

### Prerequisites

- Windows 10 or 11 (64-bit)
- [Node.js](https://nodejs.org) 18+ for the dashboard
- To build from source: MinGW-w64 GCC (`winget install BrechtSanders.WinLibs.POSIX.UCRT`), CMake, and Python 3 for the tests

### Install

Download `PageForge-1.0.0-win64.zip` from the [Releases](../../releases) page and unzip it, or build it yourself:

```powershell
git clone https://github.com/mirazihsan21-web/PageForge.git
cd PageForge
.\build.ps1 -Test     # build everything and run all tests
.\package.ps1         # creates dist\PageForge-1.0.0-win64.zip
```

### Quick start

1. Double-click **`Start cache.cmd`**. The cache listens on `127.0.0.1:6379`.
2. Use it from any Redis client:

```console
> redis-cli set user:1 "{\"name\":\"Alice\"}"
OK
> redis-cli get user:1
"{\"name\":\"Alice\"}"
```

```python
import redis                      # pip install redis
r = redis.Redis(port=6379)
r.set("page:/home", html, ex=300) # cache for 5 minutes
r.get("page:/home")
```

3. Double-click **`Start dashboard.cmd`** (or run `.\start.ps1` from source) and open http://localhost:7323. From there you can start and stop the cache, watch its RAM, type commands, load test data and take RAM away to watch it react.

## Usage

### Command-line options

```text
pfcache [--port 6379] [--bind 127.0.0.1] [--requirepass PW] [--maxmemory 512mb]
        [--reserve 1gb] [--capacity 2gb] [--min-ram SIZE] [--no-compress] [--stats 500]
        [--snapshot FILE] [--save-every 300] [--io iocp|threads]
```

### Supported commands

- **Strings and keys:** `GET SET` (with `EX PX EXAT PXAT NX XX KEEPTTL GET`), `MGET MSET SETNX SETEX PSETEX GETSET GETDEL DEL UNLINK EXISTS INCR DECR INCRBY DECRBY APPEND STRLEN GETRANGE EXPIRE PEXPIRE EXPIREAT PEXPIREAT TTL PTTL PERSIST TYPE RENAME RENAMENX KEYS SCAN DBSIZE FLUSHDB FLUSHALL`
- **Hashes:** `HSET HMSET HSETNX HGET HMGET HDEL HEXISTS HLEN HSTRLEN HGETALL HKEYS HVALS HINCRBY HINCRBYFLOAT HSCAN`
- **Server:** `INFO CONFIG GET MEMORY USAGE PING ECHO SELECT TIME AUTH HELLO MULTI EXEC DISCARD QUIT SHUTDOWN SAVE LASTSAVE`

Pipelining and inline commands work too. Transactions are atomic, because the data thread runs a whole `MULTI`…`EXEC` batch with no other client in between. Using a hash command on a string (or the other way round) gives Redis' `WRONGTYPE` error. `INFO pageforge` shows the compression state.

### Windows service

Run it as a service so that it starts with Windows and restarts itself after a crash (admin terminal):

```console
> bin\pfcache.exe service install --port 6379 --maxmemory 1gb --snapshot C:\ProgramData\PageForge\pfcache.snap
> bin\pfcache.exe service start
```

### Persistence

With `--snapshot FILE`, pfcache loads the file when it starts and saves it every 5 minutes if anything changed, on `SAVE`, and when it stops (Ctrl+C, `SHUTDOWN`, service stop or reboot).

### Tools

| Program | Purpose |
|---|---|
| `pfcache.exe` | The cache server |
| `pfbench.exe` | Load tester and data checker for any Redis server: `pfbench bench -c 50 -n 200000 -P 16`, `pfbench fill --keys 100000`, `pfbench verify --keys 100000` |
| `pfhog.exe` | Takes real RAM away for testing: `pfhog 4gb --seconds 30`, `pfhog --leave 1500mb` |
| `pageforge.exe` | The paging lab engine behind the dashboard |
| `productdb.exe` | Example program for the `pf::Memory` library |

### Using the library: `pf::Memory`

Any C++ program can take its big data from `pf::Memory` instead of `new` and get the same automatic behaviour:

```cpp
pf::Memory mem(64 << 20);                         // 64 MB of data
Product* table = mem.alloc<Product>(1'000'000);   // use it like any array
```

With plenty of free RAM it commits the region up front: zero page faults, as fast as `new`. When RAM gets tight it lowers its RAM cap and compresses what the program is not using. `engine/examples/productdb.cpp` is a worked example: a shop database that keeps running inside 32 MB when another program squeezes it, with the same checksum.

The [user guide](docs/USER-GUIDE.md) covers all options, the service, connecting from other languages, and troubleshooting.

## How it works

### Architecture

```
 clients ──TCP──► IOCP workers ───batch of commands──► data thread ──► keyspace (index, LRU, TTLs)
 (any Redis      (one per core)      (mutex + condition    the ONLY thread       │ values live in
  client)        recv, parse, send   variable queue)       touching the data     ▼
                                                                        pf::Memory region ◄── monitor thread:
                                                                        page faults (VEH)     GlobalMemoryStatusEx
                                                                        LZ4 compressed pages  every 50 ms → RAM cap
```

### Memory states

| State | When | What it does |
|---|---|---|
| **Relaxed** | Windows has more free RAM than the reserve (`max(512 MB, 10% of RAM)`) | Values sit in RAM, as in any cache |
| **Compressing** | Free RAM drops below the reserve plus what the cache holds | Lowers its own RAM cap and compresses the coldest pages (Clock policy, LZ4); reads bring them back on demand |
| **At its limit** | Only with `--maxmemory`: even compressed, the data does not fit | Drops least-recently-used keys, like Redis' `allkeys-lru` |

The rule: **other programs' memory pressure is met only by compression.** A spike in some other program never costs you data; only a limit you set yourself makes the cache drop keys. Writes that would cross that limit first evict LRU keys themselves, so a fast writer cannot run far past it. While 80 MB of random data was written into `--maxmemory 32mb`, use peaked at 36.7 MB and settled at 32.0 MB. The limit covers the values, the compressed copies and the keys; the process itself needs a few MB more when quiet, and about 20–35 MB with up to 200 busy clients.

### The pager

The pager is a user-space virtual memory manager on real CPU page faults:

1. The region is reserved with `VirtualAlloc(MEM_RESERVE, PAGE_NOACCESS)`.
2. A first access raises an access violation, which a vectored exception handler catches.
3. The handler commits the page (`VirtualAlloc(MEM_COMMIT)`), decompresses its contents if it had been moved out, and grants access with `VirtualProtect`. The program then carries on.
4. When the frame budget is full, Clock picks a page that was not used recently (software reference bits).
5. That page is made read-only, compressed with LZ4 and decommitted with `VirtualFree`. Write-protecting it first is what makes concurrent eviction safe: a writer that arrives mid-eviction waits instead of losing its write.

Eviction runs in the background: a kswapd-style scanner thread fills a bounded buffer (two Win32 semaphores and a critical section), and a pool of compressor threads drains it. Details are in [docs/DESIGN.md](docs/DESIGN.md).

### Cache internals

- **Data thread, like Redis.** One thread owns the keyspace, so the data needs no locks and every page fault happens on that thread. Network threads parse the protocol and hand whole pipelined batches over, so one hand-off serves many commands.
- **I/O completion ports.** One worker thread per CPU core serves every connection through one completion port. Idle connections hold no buffer: receives are "zero-byte" and only signal that data has arrived. A connection can have a receive, a send and a batch of commands in flight at once, so **reading never waits for sending**. Without that, a client that writes a long pipeline before reading any reply (redis-py does) fills both socket buffers and client and server wait for each other forever: a deadlock by circular wait, which testing found and a test now guards. The older thread-per-client model is still available (`--io threads`).
- **Values live in PageForge memory.** An arena allocator (size classes and 256 KB chunks; large values get whole pages) sits inside a `pf::Memory` region. Freed large values are discarded: their RAM and compressed copy are released at once, like `madvise(MADV_DONTNEED)`. Keys and the index stay in ordinary memory, so freeing a value never has to fault its page back in.
- **Hashes.** Field names sit in ordinary memory like keys; field values sit in the paged arena, so cold ones are compressed too. A hash is evicted whole, never torn.
- **Crash-safe snapshots.** `SAVE` writes every key to `FILE.tmp`, forces it to disk (`FlushFileBuffers`), then renames it over the old file in one atomic step (`MoveFileEx` with write-through), so a crash leaves either the old snapshot or the new one, never half of one. A writer thread does the disk writes while the data thread encodes the next chunk. Values are LZ4-compressed in the file, keys go in LRU order, and a CRC-32 catches a damaged file, which is set aside as `FILE.bad` rather than half-loaded. `SAVE` pauses clients like Redis' `SAVE`; Windows has no `fork()`, so there is no `BGSAVE`.

## Performance

Measured on an Intel i5-11400H laptop (6 cores), Windows 11, 16 GB RAM, GCC 16.2.

### Against Redis under a memory limit

Real Redis 8.12.2 and pfcache on the same laptop, both with `--maxmemory 40mb` (Redis with `allkeys-lru`). 100,000 keys of 1 KB (95 MB) were written, then read at random by 50 clients:

| 40 MB limit | Keys kept | Reads that found their key | Requests/s | Process memory |
|---|---|---|---|---|
| **pfcache**, JSON-like text | **95,900** | **96%** | 47,900 | 46–47 MB |
| Redis, JSON-like text | 37,200 | 37% | 40,100 | 49–50 MB |
| pfcache, random bytes | 31,600 | 32% | 87,100 | 45–46 MB |
| Redis, random bytes | 37,400 | 37% | 40,400 | 49–50 MB |

On text, pfcache keeps **2.6 times as many keys** at about the same speed, and in a real application each miss is a trip to the database. **On data that does not compress** (random bytes, JPEG, zipped data) **Redis keeps more keys.**

Hashes (50,000 hashes of 10 fields × 200 bytes, 100,000 pipelined `HGET`s from redis-py):

| 40 MB limit | Hashes kept | Pipelined `HGET`/s |
|---|---|---|
| **pfcache**, JSON-like text | **20,800** | 107,000 |
| Redis, JSON-like text | 14,800 | 78,700 |
| pfcache, random bytes | 12,500 | 113,000 |
| Redis, random bytes | 15,000 | 78,500 |

### Against Redis with plenty of RAM

| Clients | pfcache req/s | Redis req/s | pfcache p50 / p99 | Redis p50 / p99 |
|---|---|---|---|---|
| 1 | 16,200 | 12,600 | 45 / 141 µs | 72 / 185 µs |
| 50 | 120,000 | 38,300 | 412 / 543 µs | 1,219 / 2,825 µs |
| 50, pipeline of 16 | 761,000 | 202,000 | 1.0 / 1.3 ms | 3.5 / 7.7 ms |

Here Redis uses less memory (113 MB against 125 MB). Redis has no official Windows version; this is the community [redis-windows](https://github.com/redis-windows/redis-windows) build on the MSYS2 layer, which probably slows its networking. The numbers compare against Redis on Windows only. Reproduce them with `python engine\tests\compat\vs_redis.py path\to\redis-server.exe`.

### Under real memory pressure

With 100,000 keys loaded and no `--maxmemory`, `pfhog` took 6 GB of the machine's RAM. The cache shrank from **120 MB to 44 MB in about 0.1 s** by compressing, dropped **no keys**, and `pfbench verify` found **every value byte-exact**.

### Network models

| | IOCP (default) | Thread per client |
|---|---|---|
| 5,000 idle clients: threads | **19** | 5,007 |
| 5,000 idle clients: private memory | **32.8 MB** | 522.7 MB |
| 50 clients, pipeline of 16 | **875,674 req/s** | 848,563 req/s |
| 500 clients | **99,474 req/s** | 95,469 req/s |
| 1 client | 25,997 req/s | 25,305 req/s |

### Pager optimizations

Each step measured on its own with `productdb --ladder`:

| Step | Page faults | System calls | Time |
|---|---|---|---|
| v1 pager | 167k | 724k | 4.92 s |
| + batched eviction | 167k | 559k (−23%) | 4.73 s |
| + prefetch (fault-around, one merged `VirtualAlloc`) | 78k (−53%) | 466k (−36%) | 3.61 s (−27%) |

### Lab measurements

| Measurement | Result |
|---|---|
| Page-fault round trip (trap + handler + resume), median / p99 | 6.9 µs / 15 µs |
| LZ4 compress / decompress one 4 KB page | 2.0 µs / 1.8 µs |
| Belady's anomaly under FIFO | 9 faults with 3 frames, 10 with 4 |
| Row-major vs column-major matrix walk | 64× more faults, 62× slower |
| Address-space changes, 1 → 8 threads | throughput falls to 0.37×: Windows serialises them per process |

### Snapshots

| 100,000 × 1 KB | JSON-like text | Random bytes |
|---|---|---|
| `SAVE` | 184 ms | 336 ms |
| File size | 28.8 MB | 98.3 MB |
| Loading at start | 138 ms | 289 ms |

## Testing

```powershell
.\build.ps1 -Test
```

`ctest` runs five suites:

- **Unit and integration (C++):** 40 test cases, about 96,000 checks. Policies and Belady's anomaly, byte-exact paging under every policy, the producer–consumer queue, multithreaded paging, sabotage detection, prefetch and batching, the RESP parser, the arena, and randomized churn tests of the keyspace against a plain model.
- **Cache end to end (Python, over TCP):** every command, binary-safe and 3 MB values, 5,000-command pipelines, 100,000 commands sent before reading any reply, expiry, AUTH, 32 concurrent clients, 114 MB of values in 40 MB with every value byte-exact, and snapshots (restart, killed process, damaged files, eight kills in the middle of `SAVE`).
- **The same suite with `--io threads`**, so both network models are checked.
- **Command-line checks:** the livelock guard, and Belady's anomaly on real faults.

Run by hand:

| Test | Command | Latest result |
|---|---|---|
| One-hour soak with real memory squeezes | `python engine\tests\soak.py --minutes 60` | Passed: 33.4 million replies checked, 0 wrong; 0 keys dropped in 23 squeezes; no leaked handles |
| Windows service | `python engine\tests\service_test.py` (admin) | Passed |
| Network models | `python engine\tests\io_models.py` | See [Performance](#network-models) |
| redis-py and node-redis compatibility | `python engine\tests\compat\redis_py_compat.py 6379 3`, `node engine\tests\compat\node_redis_compat.mjs 6379 3` | Pass on RESP2 and RESP3 |

## Project structure

```
PageForge/
├── engine/
│   ├── src/
│   │   ├── vm/          pager: fault handler, eviction, policies, kswapd, bounded queue, LZ4 store
│   │   ├── lib/         pf::Memory library and RAM budget
│   │   ├── cache/       pfcache: server, RESP protocol, keyspace, arena, snapshots
│   │   ├── workloads/   lab workloads
│   │   ├── bench/       benchmarks and the advisor
│   │   └── telemetry/   event recording for the dashboard
│   ├── apps/            pfcache, pfbench, pfhog
│   ├── examples/        productdb (library example)
│   ├── tests/           C++ and Python test suites
│   └── third_party/     LZ4, doctest
├── server/              Node.js bridge for the dashboard
├── web/                 dashboard (HTML, CSS, JavaScript)
├── docs/                design, concepts, user guide, screenshots
├── video/               demo video source (Remotion)
├── build.ps1            build and test
├── start.ps1            start the dashboard
└── package.ps1          build the release zip
```

## Documentation

| Document | Contents |
|---|---|
| [User guide](docs/USER-GUIDE.md) | Options, service, clients in other languages, troubleshooting |
| [Design](docs/DESIGN.md) | Architecture and design decisions |
| [OS concepts](docs/CONCEPTS.md) | Each operating-systems concept and where it lives in the code |
| [Compression 101](docs/COMPRESSION-101.md) | How LZ4 and page compression work |
| [Q&A](docs/INTERVIEW.md) | Common questions about the design |

| Live paging | Belady's anomaly | Sabotage |
|---|---|---|
| ![Live paging](docs/img/live.png) | ![Belady's anomaly](docs/img/belady.png) | ![Sabotage](docs/img/sabotage.png) |

## Limitations

- **Strings and hashes only.** No lists, sets, sorted sets, streams, Lua, pub/sub, `WATCH`, replication or clustering. It is a cache, not a database.
- **Snapshots, not a log.** A crash loses what changed since the last snapshot (up to `--save-every` seconds), and `SAVE` pauses clients while it runs (about 0.2–0.35 s per 100,000 keys of 1 KB).
- **Windows only** (vectored exceptions and `VirtualAlloc`). The design maps to POSIX `mprotect` + `SIGSEGV`.
- **One data thread**, like Redis: commands run one at a time.
- **Reading a compressed value costs a page fault** (~15 µs plus decompression), so a squeezed cache is slower than one that fits.
- **No gain on data that does not compress** (images, video, encrypted or zipped data); Redis keeps slightly more keys there.
- `SCAN` walks the hash table by position, so keys added or removed during a scan may be missed or repeated.
- Compressed values stay compressed after pressure ends, until they are read.

## Related work

Redis, Memcached, KeyDB, Dragonfly and Garnet keep values uncompressed in RAM and evict when memory runs out (Memcached's extstore moves values to flash). Operating systems compress memory system-wide (Windows memory compression, Linux zram/zswap, macOS), but they don't know which data is a cache entry. Application-level compression exists too: Redis users compress values in the client, and [emeryberger/smash](https://github.com/emeryberger/smash) is a compressed allocator for Linux.

PageForge combines these: a drop-in Redis-protocol cache whose memory follows the computer's free RAM, compressing cold values instead of evicting them, so that only a limit you set yourself drops data.

## License

[MIT](LICENSE). LZ4 (BSD-2-Clause) and doctest (MIT) are bundled under their own licences.
