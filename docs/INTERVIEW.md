# Viva and interview questions

Short answers you can give out loud, with where to point in the code.

### What does PageForge do, in one minute?

It is a user-space virtual memory manager. It reserves a large block of address space but allows only a fixed number of pages to have real RAM. When the program touches a page without RAM, the CPU raises an access violation. My handler catches it, evicts another page if needed (compressing it with LZ4), commits RAM for the faulting page, restores its contents and resumes the program. The dashboard shows every page live, and Windows' own memory counter proves it is real.

### Is this a simulation?

No. Every fault is a real hardware exception, and every eviction is a real `VirtualFree(MEM_DECOMMIT)`. The *Is the paging real?* chart plots `GetProcessMemoryInfo().PrivateUsage`: the workload touches 16 MB but Windows charges only the budget plus the compressed store. The only simulated thing is OPT, because it needs to know the future.

### How can user code handle page faults?

`AddVectoredExceptionHandler` registers a function that Windows calls before any `__try` / `catch` handler. When it returns `EXCEPTION_CONTINUE_EXECUTION`, the faulting instruction runs again. Linux has the same idea with `mprotect` and a `SIGSEGV` handler (Appel & Li, 1991). `pager.cpp:133`, `:188`.

### What is the difference between a major and a minor fault here?

A major fault needs the page's data brought back: commit, decompress, about 7 µs. A minor fault happens on a page that is still in RAM but was made NOACCESS to track whether it is being used; we only set its reference bit and restore access.

### How does Clock work without hardware reference bits?

Windows does not let user code read the MMU's accessed bit. When the Clock hand clears a page's bit, I set the page to NOACCESS. If the program touches it again, it faults; that fault sets the bit and restores access. This is the Babaoglu & Joy technique from BSD on the VAX. `pager.cpp:467`.

### Why does Clock have fewer faults but sometimes run slower?

Its extra minor faults cost about as much as the major faults it saves, because our "disk" is fast compressed RAM (2 µs). With a real disk (100+ µs per major fault), fewer major faults would win easily. The advisor states this when it happens.

### Explain Belady's anomaly.

With FIFO, more frames can mean more faults. 1 2 3 4 1 2 5 1 2 3 4 5 gives 9 faults with 3 frames and 10 with 4. It happens because FIFO is not a *stack algorithm*: the set of pages kept with n frames is not always a subset of the set kept with n + 1. LRU and OPT are stack algorithms and cannot show the anomaly. PageForge reproduces it on real page faults, and the simulator agrees.

### What is thrashing, and how does the advisor find it?

Thrashing is when the working set does not fit in RAM, so the program spends its time faulting instead of working. The advisor runs every policy at several budgets and finds the largest runtime jump between neighbouring budgets: the cliff. It recommends the smallest budget that already captures 90% of the possible speed-up. It also estimates Denning's working set: the average number of distinct pages in a window of τ references. `bench.cpp:60`.

### Show me the race condition.

Safe eviction is: make the page read-only, compress, decommit. In sabotage mode the read-only step is skipped. If a thread writes after compression read the page but before decommit, the saved copy is old and the write disappears. Every thread verifies each value it reads, so lost writes are counted and the page turns red. With the safe protocol, a writer faults on the read-only page, sees that it is Evicting, and waits on the condition variable. `pager.cpp:383`.

### That is a TOCTOU bug, isn't it?

Yes, time-of-check to time-of-use: the compressor checks (reads) the page and later uses that snapshot as the truth, while a writer changes the page in between. Real kernels avoid it the same way: they unmap or write-protect a page before writing it out.

### Where is the producer–consumer problem?

kswapd produces victims and the compressor threads consume them through a bounded buffer. One semaphore counts free slots (the producer waits on it), one counts full slots (consumers wait on it), and a critical section protects the indices. A test pushes 80,000 items through 4 producers and 4 consumers and checks each is delivered exactly once. `bounded_queue.hpp`, `tests/test_queue.cpp`.

### Did more threads make it faster?

Background compressors moved eviction off the fault path: direct reclaims dropped from 70k to 2k. Total runtime did not improve, though. My `vmscale` experiment shows why: `VirtualAlloc`, `VirtualProtect` and `VirtualFree` on *separate private pages* from 8 threads give 0.37× the single-thread throughput, because Windows serialises changes to one address space. That is a measured kernel limit, not a bug in the pager.

### Which synchronisation primitives do you use, and why?

* `SRWLOCK` + `CONDITION_VARIABLE` for the page table: lightweight, and the condition variable lets threads sleep until a page finishes eviction.
* Win32 semaphores + `CRITICAL_SECTION` for the bounded queue, the textbook solution.
* An auto-reset event to wake kswapd.
* Atomics for statistics, so the telemetry thread never takes the page-table lock.

### Can it deadlock?

The handler never evicts while holding the lock; it marks the victim Evicting, releases the lock, then does the system calls. Waiters only wait for a state change that the evicting thread always makes. Re-entry is blocked by a thread-local flag. The one true livelock, an instruction straddling two pages with a one-frame budget, is prevented by the 8-frame minimum and detected by a guard. `pager.cpp:196`, `:204`.

### Why do workload threads own separate pages?

If two threads share a page, thread B might fault on it after thread A committed it but before A finished copying the contents in, and B would read zeros. The fix is to decompress into a second, private view of the memory and only then expose the page. That is future work; ownership keeps the design correct now.

### Why LZ4?

Speed. A fault blocks the program, so decompression must be quick: about 2 µs per page here. LZ4 gets around 4× on our record-style data, and zero pages cost nothing. Compression saved 78% of the memory for evicted pages at a 24% runtime cost. See `COMPRESSION-101.md`.

### How fast is one page fault?

About 6.9 µs median for the full round trip (trap, Windows exception dispatch, our handler, resume), 15 µs at p99. 5.8 µs of it is inside the handler, which makes 3 system calls per fault. An access to a page already in RAM takes under 0.1 µs, so a fault costs about 100 times more.

### Why is column-major traversal so slow?

Each matrix row is one page. Walking down a column touches a different page on every access, so with only part of the matrix in RAM almost every access faults: 64× more faults and 62× the runtime for the same work. Loop order is a memory-system optimisation.

### What would you do next?

A POSIX backend with `mprotect` + `SIGSEGV` and CI with ThreadSanitizer; the double-mapping fix so threads can share pages; LRU-aging and WSClock policies; prefetching (fault-around) for sequential workloads; a GitHub Pages build of the replay viewer.

### What is new here, honestly?

Compressed paging and user-space fault handling are old ideas. As far as I could find, a visual lab that drives page-replacement policies, Belady's anomaly, thrashing and a switchable race condition from *real* page faults, with the OS's own counters as evidence, has not been done before.

## The optimizer

### Is PageForge better than Windows memory compression or zram?

No, not for the system as a whole: those run in the kernel, where a fault costs about 1 µs, while ours costs about 15 µs (a CPU trap plus three system calls). PageForge is per-application: a program opts in, picks its own RAM cap, sees exactly what it costs, and Auto mode finds the smallest cap that does not slow it down. Measured on productdb: 61 MB of data held in 32 MB (−47%) with an identical checksum, at about 12× the runtime of plain memory. That trade is only worth it when RAM is the hard limit.

### Which optimization helped most, and how do you know?

Prefetching. The ladder runs the same program with one change at a time: prefetch cut page faults by 53% and time by about 27%. Batched eviction cut system calls by 23%. Fault and syscall counts are exact; times vary 10–20% between laptop runs, so I compare them over repeated runs.

### How does Auto decide how much RAM to use?

It measures useful work per fault: time not spent in the fault handler, divided by faults, every 100 ms. Starting at the cap, it tries a 10% smaller limit and keeps it unless work per fault drops by more than 8% (15% over a streak). Walking down finds the thrashing cliff; walking up in small steps cannot see a cliff that is more than one step away (my first version did exactly that and starved the program). I first used "fraction of time in faults", but that stays near 100% when a program is fault-bound, so it could not tell a harmless shrink from a harmful one.

### Why is prefetching only done for pages the thread owns?

If thread A prefetches a page that thread B uses, B could read that page after it is committed but before its contents are decompressed, and see zeros. Ownership rules that out; it is the same restriction as Chen's fault-in race.

### Why is there no on/off switch?

The library decides by itself. With enough free RAM it commits the whole region up front and does nothing, so there are zero page faults and the program runs at plain-memory speed (measured: 0.25 s vs 0.25 s). A monitor thread checks free RAM every 50 ms, and at once when it is signalled. When RAM gets tight it lowers the frame cap and evicts in chunks of 64 pages, so RAM never overshoots during the squeeze. When RAM returns it raises the cap again. "Off" still exists inside the code only as the measuring stick for the comparison.

### How fast does it react to a memory squeeze?

In the productdb demo, free RAM drops from plenty to 32 MB. PageForge was back under 32 MB within 0.16–0.32 s, while plain memory stayed 29 MB over. The first version evicted thousands of pages in one batch: their compressed copies existed before any RAM was freed, so RAM briefly rose to 74 MB. Evicting in chunks fixed that.

## The cache server (pfcache)

**What is the product, in one sentence?**
A Redis-compatible cache for Windows that, when RAM gets tight, compresses the values nobody is reading instead of deleting them, so it keeps far more keys in the same RAM.

**Why is that useful?**
A cache miss means a slow trip to the database. I compared it with real Redis 8.12 on the same PC, both limited to 40 MB, with 100,000 JSON-like values of 1 KB. Redis kept 37% of the keys; pfcache kept 96%. So 37% of reads found their key in Redis and 96% in pfcache, at about the same speed (40k and 48k requests per second).

**Is it better than Redis, then?**
For one job: caching text-like data on Windows when RAM is short. Redis has far more features, and on data that does not compress it does slightly better (37% of keys kept against 32%), because pfcache spends some of its RAM on uncompressed hot pages and gets nothing back. With plenty of RAM, pfcache was 1.3 to 3.8 times faster in my test, but that was an unofficial Windows build of Redis running on a Unix compatibility layer. I did not test Redis on Linux, so I make no claim about it.

**What did comparing with Redis teach you?**
That I was measuring my own memory wrongly. pfcache reported 40 MB while Windows said the process used 88 MB. There were three causes: page tables built at startup for 2 GB of address space (about 20 MB), gaps in the Windows heap holding compressed pages (about 20 MB), and keys that cost more than I counted. I built the tables on demand, wrote a slab allocator for the compressed pages, and corrected the count. The process now uses 44 to 47 MB; Redis uses 49 to 50 MB with the same limit.

**What did the long-run test find?**
Under heavy mixed traffic, a 64 MB limit was exceeded by up to 13 MB. The data was within the limit; the extra was external fragmentation in my slab allocator. When the mix of block sizes changed, spans built for the old sizes stayed half empty. I added compaction, like Linux's `zsmalloc`: blocks from the emptiest spans move into gaps in the others, and the empty spans go back to Windows. It can move blocks safely because only the page table points to them, and it updates that entry while holding the pager's lock. Use now averages 64.0 MB and peaked at 67.6 MB. `store.cpp`, `begin_compact`; `pager.cpp`, `compact_store`.

**Why one data thread? Isn't that slow?**
Redis does the same. One owner means the data needs no locks, and every page fault happens on one thread, which the pager's per-thread page ownership requires. Network threads do the slow parts (network I/O, protocol parsing) in parallel, and pipelined commands travel as one batch. Measured: 120k requests/s with 50 clients, 761k with pipelining.

**How do the network threads and the data thread communicate?**
Producer–consumer. A network thread pushes a job (one connection's batch of commands) into a queue guarded by a mutex and signals a condition variable. The data thread wakes, swaps the whole queue out under the lock, runs the jobs without holding it, and signals each job's completion. In IOCP mode it posts a completion packet to the port (`PostQueuedCompletionStatus`), so the reply is sent by whichever worker picks it up. In threads mode it sets the client thread's auto-reset event. `server.cpp`, `enqueue`, `finish` and `data_loop`.

**What is IOCP and why did you switch to it?**
An I/O completion port is Windows' scalable I/O model (Linux's closest equivalents are epoll and io_uring). Instead of one blocked thread per socket, you start operations asynchronously and a small pool of worker threads waits on one port for "this operation finished" packets. With thread per client, 5,000 idle connections needed 5,006 threads and 522 MB. With IOCP they need 19 threads and 33 MB, at the same throughput (measured again after the deadlock fix: 111k requests/s with 50 clients, 876k with pipelining, 26k for a single client, all within a few percent of thread per client).

**How do you keep a connection consistent when any worker can pick it up?**
My first version allowed exactly one operation in flight per connection (a receive, a batch at the data thread, or a send), so whichever worker got the completion owned the connection and no lock was needed. That turned out to cause a deadlock (next question). Now a receive, a send and a batch can all be in flight, each with its own OVERLAPPED, so their completions can arrive on two workers at once. A per-connection `SRWLOCK` (8 bytes, uncontended almost always) guards the state, and a count of operations in flight decides who frees the connection: closing the socket makes every posted operation complete with an error, and the last one to come back deletes it. The data thread owns the session while a batch runs, so workers read only a copy of its "closing" flag.

**Did you ever have a deadlock?**
Yes, a real one, found by the hash benchmark. redis-py's `pipeline()` writes all its commands before reading any reply. With 100,000 `HGET`s, pfcache's replies filled the client's receive buffer, so pfcache's send could not finish, and pfcache did not read more commands until it had. The client, meanwhile, could not finish writing because pfcache had stopped reading. Each side held a full buffer and waited for the other: hold-and-wait plus circular wait, two of the four Coffman conditions. Nothing crashed; both processes sat at 0% CPU forever. Both network models had it, so it was in the design from the start. Redis does not, because it keeps reading and queues replies in memory. The fix breaks hold-and-wait the same way: reading never waits for sending. To bound memory, a client whose unsent replies pass 1 GB is disconnected, as Redis' output-buffer limit does. A test now sends 100,000 commands before reading anything, in both models, and the A/B benchmark against the previous build showed no speed cost.

**What is a zero-byte receive?**
The first IOCP version gave every connection its own 64 KB read buffer, because an overlapped receive needs its buffer until the data arrives. 2,000 idle clients then cost 128 MB. Now the posted `WSARecv` has an empty buffer and only reports that data has arrived. The worker then reads it with a non-blocking `recv` into its own thread's buffer. Replies are first sent with a plain non-blocking `send`; only when the socket buffer is full does it fall back to an overlapped `WSASend`. That cut the memory to 33 MB for 5,000 idle clients and saved a completion per request.

**When does it drop keys?**
Only when you set `--maxmemory` and even the compressed data does not fit; then it drops least-recently-used keys, like Redis' `allkeys-lru`. Pressure from other programs is answered by compression only. I learned that from a bug: under real pressure from `pfhog` the first version dropped all 100,000 keys because Windows' free RAM dipped below the reserve. A cache must not destroy its data because another program spiked.

**How do you know the data survives compression?**
`pfbench fill` writes values generated from each key's number and `pfbench verify` regenerates and compares every byte. It passes after simulated squeezes, after real squeezes with `pfhog`, and in the automated test (114 MB of values in 40 MB of RAM).

**How is free RAM measured, and how does it react so fast?**
`GlobalMemoryStatusEx` every 50 ms in a monitor thread turns free RAM minus a reserve into a RAM budget. Writes also check the budget immediately (`Memory::enforce`), so a fast writer cannot run far past the limit between checks. Under real pressure it went from 120 MB to 44 MB in about 0.1 s once free RAM ran low.

**What happens to a deleted value's memory?**
Small values go back to their size class's free list and are zeroed, so a page full of freed blocks becomes a zero page that costs nothing. Large values are discarded: the pages are decommitted and the compressed copy dropped at once (`Pager::discard`, like `madvise(MADV_DONTNEED)`).

**How does it run as a Windows service?**
`pfcache service install` registers it with the Service Control Manager: it starts automatically, runs as the low-privilege *LocalService* account, and Windows restarts it after 5, 10 and 30 s if it crashes. When Windows starts it, `StartServiceCtrlDispatcher` connects the process to the SCM. A control handler runs on the SCM's thread and turns a STOP request into the same `Server::stop` that Ctrl+C uses. The service reports *start pending*, *running* and *stopped* with `SetServiceStatus`. `service_test.py` checks it end to end, including killing the process and watching Windows restart it.

**Why LocalService and not SYSTEM?**
Least privilege. A network server that parses input from clients should not run with full control of the machine. LocalService can listen on a port and write its own log, nothing more. The cost: it cannot read files in users' folders, so `install` refuses to register a pfcache.exe that lives there.

**How does it keep data across a restart?**
`--snapshot FILE`. At start the data thread loads the file before the first command. It saves every 5 minutes if anything changed, on `SAVE`, and on any stop (Ctrl+C, `SHUTDOWN`, service stop). 100,000 keys of 1 KB save in about 0.2 s and load in about 0.14 s.

**What if it crashes in the middle of saving?**
Nothing is lost that was already saved. It never writes over the snapshot: it writes `FILE.tmp`, calls `FlushFileBuffers` (Windows' `fsync`, so the bytes are on the disk and not only in the file cache), then `MoveFileEx` with `REPLACE_EXISTING | WRITE_THROUGH`, an atomic rename. At every moment the name points to a complete file, either the old one or the new one. The test kills pfcache at random moments during `SAVE` eight times; the snapshot was complete every time, sometimes the old one and sometimes the new one. A CRC-32 at the end of the file also catches a damaged or cut-off file. pfcache then keeps it as `FILE.bad` and starts empty, instead of half-loading it.

**Why does SAVE block? Redis has BGSAVE.**
Redis' `BGSAVE` calls `fork()`: the child gets a copy-on-write view of memory frozen at that instant and writes it while the parent keeps serving. Windows has no `fork`. I could build copy-on-write myself, since the pager already controls page protection, but that is risky to add at the end. So `SAVE` pauses clients for about 0.2 s per 100,000 keys, and I say so in the limitations. What I did overlap: the data thread encodes 1 MB chunks while a writer thread writes the previous ones to disk, connected by the semaphore bounded buffer.

**How are hashes stored, and why that way?**
A key's entry holds either a string or a pointer to a hash: a small hash table from field name to (offset, length) in the paged arena. Field names stay in ordinary memory, like keys, so looking one up never faults a page in; field values sit in the arena, so cold fields get compressed like any value. With 50,000 hashes of JSON-like text in 40 MB, pfcache kept 20,800 and Redis 14,800. With random bytes Redis kept more (15,000 against 12,500), because each field costs pfcache more bookkeeping than Redis' compact encodings.

**How do you make sure eviction never leaves half a hash?**
Writing a field may need room, and making room evicts the least recently used keys. If the hash being written were itself the oldest, it could evict itself halfway through `HSET`. So `hash_put` pins the key while it allocates and `evict_one` skips a pinned key. A test writes 36 MB of hashes into 16 MB, then checks that every hash still there has every field it was given. Snapshots store a whole hash as one record, so a crash never saves half of one either.

**Why save keys in LRU order?**
On load they are inserted oldest first, so the LRU list comes back in the same order. If the cache restarts with a smaller `--maxmemory`, the keys it drops are the least recently used, as if it had never stopped.

**What does it not do?**
Only string values; no replication or clustering; snapshots but no append-only log; Windows only; one data thread, as in Redis. Reading a compressed value costs a page fault, so a squeezed cache is slower than one that fits.
