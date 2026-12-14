# PageForge demo video, version 3: voice Eric, full feature coverage

Version 2's narration (Eric, academic tone) plus scene 7, which covers persistence, operations and the remaining lab features. Rendered as `video/out/pageforge-demo-v3.mp4` (Remotion composition `PageForgeV3`). Scenes 1–6 and 8 reuse version 2's voice clips; only scene 7 is new.

## The scenes

### Scene 1: A cache that never loses a key

> PageForge is a Redis-compatible cache that responds to memory pressure by compressing data rather than evicting it. Here, a hundred thousand keys are loaded, and the available RAM is then reduced to forty megabytes. The cache compresses its least recently used values and contracts from a hundred and twenty megabytes to forty-four. No key is lost, and every value is verified byte for byte.

### Scene 2: Mechanism: real page faults

> Beneath it is a user-space virtual memory manager driven by genuine CPU page faults. The region is reserved with VirtualAlloc and left inaccessible. On first access, the processor raises an access violation; a vectored exception handler commits the page, restores its contents, and grants access with VirtualProtect, within a few microseconds.
>
> When the frame budget is exhausted, the Clock algorithm selects a page that has not been referenced recently. It is made read-only, compressed with LZ4, and decommitted with VirtualFree. Windows' own accounting confirms the result: sixteen megabytes of data served from two megabytes of RAM.

### Scene 3: Concurrency and synchronisation

> Eviction is concurrent. A scanner thread, modelled on Linux's kswapd, places victims in a bounded buffer synchronised by two semaphores and a critical section, and a pool of compressor threads consumes them: the classic producer-consumer problem.
>
> Write-protecting a page before compression is what prevents a race. With that step removed, concurrent writes are lost; with it restored, the loss is zero.

### Scene 4: Classical results on real faults

> The same mechanism reproduces classical results on real faults. FIFO, Clock and Random are compared on an identical workload. Belady's anomaly appears: under FIFO, four frames incur more faults than three. The advisor locates the thrashing point, and a column-major traversal produces sixty-four times more page faults than a row-major one.

### Scene 5: Optimization

> Applied to a shop database, the library preserves an identical checksum while its memory is withdrawn. Measured individually, batched eviction reduces system calls by about a quarter, and prefetching adjacent pages halves the page faults.

### Scene 6: Performance against Redis

> The cache implements the Redis protocol over I/O completion ports, so standard clients work unchanged. Under the same forty-megabyte limit as Redis, it retained two point six times as many keys, and sustained a hundred and twenty thousand requests per second against thirty-eight thousand. For incompressible data, Redis retains more.

### Scene 7: Built for real operation

> Beyond paging, the cache is built for real operation. Hashes, transactions and pipelining follow Redis semantics, and a configured memory limit evicts the least recently used keys. Snapshots are crash-safe: written to a temporary file, flushed to disk, and swapped in with one atomic rename, so a crash mid-save leaves the previous snapshot intact. I/O completion ports serve five thousand idle clients with nineteen threads instead of five thousand. The cache also runs as a Windows service that restarts itself after a failure. Under genuine pressure from another process, it contracts within a tenth of a second. Every run can be replayed, and the lab measures fault latency, compression and thread scaling.

### Scene 8: Verification

> Correctness is verified by five test suites, and a one-hour soak test checked thirty-three million replies without a single error. Testing also exposed a genuine deadlock, which is now resolved.
>
> PageForge: an operating system's memory manager, reimplemented and measured. The code is available on GitHub.

## Text to paste into ElevenLabs

Model Eleven Multilingual v2, voice Eric. One clip per scene.

**Scene 1**
```
PageForge is a Redis-compatible cache that responds to memory pressure by compressing data rather than evicting it. Here, a hundred thousand keys are loaded, and the available RAM is then reduced to forty megabytes. The cache compresses its least recently used values and contracts from a hundred and twenty megabytes to forty-four. No key is lost, and every value is verified byte for byte.
```

**Scene 2**
```
Beneath it is a user-space virtual memory manager driven by genuine CPU page faults. The region is reserved with Virtual Alloc and left inaccessible. On first access, the processor raises an access violation; a vectored exception handler commits the page, restores its contents, and grants access with Virtual Protect, within a few microseconds. <break time="0.6s" /> When the frame budget is exhausted, the Clock algorithm selects a page that has not been referenced recently. It is made read-only, compressed with L Z 4, and decommitted with Virtual Free. Windows' own accounting confirms the result: sixteen megabytes of data served from two megabytes of RAM.
```

**Scene 3**
```
Eviction is concurrent. A scanner thread, modelled on Linux's K swap D, places victims in a bounded buffer synchronised by two semaphores and a critical section, and a pool of compressor threads consumes them: the classic producer-consumer problem. <break time="0.6s" /> Write-protecting a page before compression is what prevents a race. With that step removed, concurrent writes are lost; with it restored, the loss is zero.
```

**Scene 4**
```
The same mechanism reproduces classical results on real faults. Fife-oh, Clock and Random are compared on an identical workload. Bell-ah-dee's anomaly appears: under fife-oh, four frames incur more faults than three. The advisor locates the thrashing point, and a column-major traversal produces sixty-four times more page faults than a row-major one.
```

**Scene 5**
```
Applied to a shop database, the library preserves an identical checksum while its memory is withdrawn. Measured individually, batched eviction reduces system calls by about a quarter, and prefetching adjacent pages halves the page faults.
```

**Scene 6**
```
The cache implements the Redis protocol over I O completion ports, so standard clients work unchanged. Under the same forty-megabyte limit as Redis, it retained two point six times as many keys, and sustained a hundred and twenty thousand requests per second against thirty-eight thousand. For incompressible data, Redis retains more.
```

**Scene 7**
```
Beyond paging, the cache is built for real operation. Hashes, transactions and pipelining follow Redis semantics, and a configured memory limit evicts the least recently used keys. Snapshots are crash-safe: written to a temporary file, flushed to disk, and swapped in with one atomic rename, so a crash mid-save leaves the previous snapshot intact. I O completion ports serve five thousand idle clients with nineteen threads instead of five thousand. The cache also runs as a Windows service that restarts itself after a failure. Under genuine pressure from another process, it contracts within a tenth of a second. Every run can be replayed, and the lab measures fault latency, compression and thread scaling.
```

**Scene 8**
```
Correctness is verified by five test suites, and a one-hour soak test checked thirty-three million replies without a single error. Testing also exposed a genuine deadlock, which is now resolved. <break time="0.6s" /> PageForge: an operating system's memory manager, reimplemented and measured. The code is available on GitHub.
```
