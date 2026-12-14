# PageForge demo video: script (3-minute cut)

Rendered video: `video/out/pageforge-demo.mp4`, built with Remotion from the files in `video/`. Narration: ElevenLabs voice Daniel at 1.12× speed. The earlier 4½-minute version of this script was replaced on 2026-12-15.

The hero is the squeeze: the cache shrinks from 120 MB to 44 MB under memory pressure without losing a key. It opens the video.

## The scenes

### Scene 1: Hero: the squeeze

**Screen:** the Cache server tab. Start the cache, Fill 100,000 keys, take the RAM away (40 MB), Check every value.

> This is PageForge: a Redis-compatible cache that never throws your data away. I fill it with a hundred thousand keys, then take the RAM away. Instead of deleting keys, it compresses the ones nobody is reading: from a hundred and twenty megabytes down to forty-four. Every key is still there, and every byte checks out.

### Scene 2: How it works: real page faults

**Screen:** Live paging with the step-by-step diagram beside it, then zooms on the page map and on Windows' memory meter.

> Underneath is a memory manager written from scratch on real CPU page faults. Memory is reserved with VirtualAlloc, but locked. When the program touches a page, the CPU faults; our exception handler brings the page in and unlocks it with VirtualProtect, in a few microseconds.
>
> When RAM is full, the Clock policy picks a page not used recently, locks it read-only, compresses it with LZ4, and hands the RAM back with VirtualFree. Windows' own meter proves it: sixteen megabytes of data in two megabytes of RAM.

### Scene 3: Threads

**Screen:** Live paging with helper threads (queue meters), then Sabotage on, then off.

> A scanner thread, like Linux's kswapd, fills a bounded queue built from two semaphores and a critical section, and compressor threads drain it: producer and consumer.
>
> The read-only lock keeps this safe. Remove it, and writes are lost. Put it back, and the count is zero.

### Scene 4: Classic OS results on real faults

**Screen:** Policy race, Belady (9 vs 10), the advisor, loop order.

> The lab reproduces textbook results on real faults. FIFO, Clock and Random race on the same program. Belady's anomaly: with FIFO, four frames give more faults than three. The advisor finds the thrashing cliff, and walking a matrix column by column causes sixty-four times more page faults.

### Scene 5: Optimization

**Screen:** Optimizer result (same answer), then the "What each optimization adds" table.

> A real shop database keeps running when its RAM is taken, with the same checksum. Batching evictions cuts system calls by a quarter, and prefetching neighbouring pages halves the page faults.

### Scene 6: Speed against Redis

**Screen:** Redis commands in the dashboard console and a live speed test, then the comparison chart.

> It speaks the Redis protocol over I/O completion ports, so existing clients work unchanged. With the same forty-megabyte limit as Redis, it kept two point six times as many keys, and served a hundred and twenty thousand requests a second against thirty-eight thousand. On data that does not compress, Redis keeps more.

### Scene 7: Proof

**Screen:** The "How we know it works" card, made in Remotion.

> Five test suites check every byte. A one-hour soak checked thirty-three million replies with zero wrong, and testing caught a real deadlock, now fixed.
>
> PageForge: an operating system's memory manager, rebuilt and proven. The code is on GitHub.

## Text to paste into ElevenLabs

Model Eleven Multilingual v2, voice Daniel, Stability 0.5, Similarity 0.75, Style 0, Speed 1.12. One clip per scene.

**Scene 1**
```
This is PageForge: a Redis-compatible cache that never throws your data away. I fill it with a hundred thousand keys, then take the RAM away. Instead of deleting keys, it compresses the ones nobody is reading: from a hundred and twenty megabytes down to forty-four. Every key is still there, and every byte checks out.
```

**Scene 2**
```
Underneath is a memory manager written from scratch on real CPU page faults. Memory is reserved with Virtual Alloc, but locked. When the program touches a page, the CPU faults; our exception handler brings the page in and unlocks it with Virtual Protect, in a few microseconds. <break time="0.6s" /> When RAM is full, the Clock policy picks a page not used recently, locks it read-only, compresses it with L Z 4, and hands the RAM back with Virtual Free. Windows' own meter proves it: sixteen megabytes of data in two megabytes of RAM.
```

**Scene 3**
```
A scanner thread, like Linux's K swap D, fills a bounded queue built from two semaphores and a critical section, and compressor threads drain it: producer and consumer. <break time="0.6s" /> The read-only lock keeps this safe. Remove it, and writes are lost. Put it back, and the count is zero.
```

**Scene 4**
```
The lab reproduces textbook results on real faults. Fife-oh, Clock and Random race on the same program. Bell-ah-dee's anomaly: with fife-oh, four frames give more faults than three. The advisor finds the thrashing cliff, and walking a matrix column by column causes sixty-four times more page faults.
```

**Scene 5**
```
A real shop database keeps running when its RAM is taken, with the same checksum. Batching evictions cuts system calls by a quarter, and prefetching neighbouring pages halves the page faults.
```

**Scene 6**
```
It speaks the Redis protocol over I O completion ports, so existing clients work unchanged. With the same forty-megabyte limit as Redis, it kept two point six times as many keys, and served a hundred and twenty thousand requests a second against thirty-eight thousand. On data that does not compress, Redis keeps more.
```

**Scene 7**
```
Five test suites check every byte. A one-hour soak checked thirty-three million replies with zero wrong, and testing caught a real deadlock, now fixed. <break time="0.6s" /> PageForge: an operating system's memory manager, rebuilt and proven. The code is on GitHub.
```

## Where each claim comes from

| Claim | Source |
|---|---|
| 120 MB down to 44 MB, every byte checks out | Cache tab, recorded live (119.7 MB → 43.6 MB; Check every value: byte-exact) |
| A fault takes a few microseconds | README lab highlights (6.9 µs median round trip); the Live tab shows 4–9 µs including decompression |
| Bounded queue from two semaphores and a critical section | `engine/src/vm/bounded_queue.hpp` |
| Belady: 4 frames give more faults than 3 (10 vs 9) | Belady tab, `belady_cli` test |
| 64× more page faults column by column | Benchmarks tab (1,024 vs 65.5k major faults) |
| A quarter fewer system calls, half the faults | Optimizer ladder (−23% system calls for batching, −53% faults for prefetch) |
| 2.6× keys, 120,000 vs 38,300 req/s | README "What it buys you"; Redis 8.12.2 community Windows build |
| 33.4 million replies, 0 wrong; deadlock found by testing | README soak test paragraph and IOCP section |
