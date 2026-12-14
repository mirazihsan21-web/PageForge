# PageForge design

## Goal

Teach virtual memory with the real thing. Each page in the dashboard is a real 4 KB page in the engine's address space, each fault is a real CPU exception, and the operating system's own counters confirm the numbers.

## Components

```
web/ (dashboard)  ◄── SSE ──  server/server.js  ◄── stdout JSON lines ──  engine/pageforge.exe
                  ──  POST /api/run  ──►         ── spawn with args ──►
```

* **Engine (C++17, Win32).** Pager, policies, compressed store, background threads, workloads, benchmarks. It prints newline-delimited JSON on stdout.
* **Bridge (Node, no dependencies).** It spawns the engine with a whitelisted command and character-checked arguments, forwards every JSON line to browsers over Server-Sent Events, records runs to `recordings/*.jsonl`, and listens on 127.0.0.1 only.
* **Dashboard (vanilla JS + canvas).** Draws the page map, charts, Belady tables and benchmark results, and replays recordings.

## Page states

```
 Untouched ──first touch──► FaultingIn ──► Resident ◄──minor fault── RefCleared
                                ▲              │  ▲                      ▲
                                │              │  └── Clock hand clears ─┘
                       major fault          evict
                                │              ▼
                        Compressed / Zero ◄── Evicting
```

| State | Protection | Meaning |
|---|---|---|
| Untouched | NOACCESS, not committed | never used |
| Resident | READWRITE | in RAM, reference bit set |
| RefCleared | NOACCESS, committed | in RAM, but the Clock hand cleared its bit; the next touch is a minor fault |
| Evicting | READONLY (safe) or READWRITE (sabotage) | being compressed |
| Compressed / Zero | not committed | contents in the store (or known to be all zeros) |
| FaultingIn | READWRITE | the owning thread is copying contents back |

## Fault path (`Pager::handle_fault`)

1. Ignore exceptions that are not access violations inside the region.
2. Re-entry check (thread-local) and the livelock guard: if the same instruction faults on the same one or two pages more than 2,000 times in a row, the process exits with code 86 and explains why. This catches an instruction that straddles two pages when only one frame is available.
3. Under the page-table lock:
   * Resident: another thread already fixed it, so retry.
   * RefCleared: minor fault. Set Resident, `VirtualProtect(READWRITE)`, tell the policy, retry.
   * Evicting or FaultingIn: sleep on the condition variable.
   * Otherwise a major fault: while committed ≥ frames, pick a victim and evict it *with the lock released* (direct reclaim).
4. Count the frame, mark FaultingIn, release the lock, `VirtualAlloc(MEM_COMMIT)`, decompress the stored copy.
5. Lock, mark Resident, insert into the policy, wake waiters, record the latency.

## Eviction protocol (`Pager::evict_page`)

| Step | Safe mode | Sabotage mode |
|---|---|---|
| 1 | `VirtualProtect(READONLY)`: later writers fault and wait | skipped, page stays writable |
| 2 | compress the page (LZ4 / zero-page / raw) | same, then an optional delay (the race window) |
| 3 | `VirtualFree(MEM_DECOMMIT)` | same: any write after step 2 is lost |
| 4 | under the lock: state Compressed/Zero, frame freed, wake waiters | same |

## Threads

* **Workload threads** each own a disjoint slice of pages. This avoids the fault-in race Raymond Chen describes: another thread could read a page after commit but before decompression has finished. Sharing pages safely would need a second, writable view of the memory used only by the handler.
* **kswapd** wakes on an auto-reset event (or every 2 ms). When free frames (frames − committed + pages being evicted) fall below the low watermark (5%), it picks victims until they reach the high watermark (12%).
* **Compressor pool:** K threads pop victims from the bounded queue and run the eviction protocol.
* **Bounded queue:** capacity max(8, 4K). Two Win32 semaphores (free slots, full slots) and a `CRITICAL_SECTION`; it counts how often each side had to block.

## Policies

All policies share one interface: `on_insert`, `on_remove`, `on_reference`, and `pick_victim`, which names the victim without removing it. The pager removes it only after the eviction succeeds. Clock is an array of slots with a hand and a reference bit; when it clears a bit it calls a hook so the pager can make the page NOACCESS. OPT is offline only.

## Telemetry

An emitter thread prints a `tick` every 50 ms: the state of every page as a string (one character per page), the Clock hand, fault counters, latency percentiles from a 0.5 µs-bucket histogram, store size and ratio, queue depth, busy compressors, system-call counters, and `GetProcessMemoryInfo` numbers.

## Decisions and trade-offs

* **Compressed store instead of a swap file:** it shows the same replacement behaviour with fewer moving parts, and it matches what Windows, macOS and Linux do first.
* **Minimum of 8 frames:** below that, instructions that touch several pages can livelock; only the Belady demo (one aligned read per page) may go lower.
* **No disk, no comparison with Windows' own paging:** Windows' standby list turns most of its faults into cheap soft faults, so the comparison would mislead.
* **Windows first:** the brief was Windows; the design maps one-to-one onto POSIX `mprotect` + `SIGSEGV`.
