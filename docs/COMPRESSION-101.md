# Compression 101 (for people who have never studied it)

## The idea in one sentence

Compression finds repetition in data and writes it down more briefly, so the same information takes fewer bytes.

## A tiny example

Take the text:

```
the cat sat. the cat sat. the cat sat.
```

Instead of storing all 38 characters, you can store:

```
"the cat sat. " then "go back 13 characters and copy 25 more"
```

That is the core trick of the **LZ family** of compressors (Lempel and Ziv, 1977), which includes LZ4. When the compressor sees bytes it has already seen, it writes a short reference back to the earlier copy instead of the bytes themselves.

Decompression just follows the instructions: copy the literal text, then repeat the earlier bytes. That is why decompression is very fast.

## Lossless

LZ4 is **lossless**: decompressing gives back exactly the same bytes, bit for bit. Memory pages must be lossless, unlike photos (JPEG) or music (MP3), which throw away detail you cannot see or hear.

## Why memory pages compress well

Real program memory is full of repetition:

* **pages of zeros**: freshly allocated memory and unused buffers;
* **repeated structures**: arrays of records with the same layout, where most fields are small numbers or the same few strings;
* **pointers**: nearby addresses share their high bytes.

PageForge's workloads hold 64-byte records (counter, id, category, short name, price), like a small database table. LZ4 squeezes them to about a quarter of their size: a **ratio of about 4×** on the dashboard.

## The numbers you will see

* **Ratio** = original size ÷ compressed size. 4× means 4 KB became about 1 KB.
* **Zero pages** are detected with a fast scan and stored as *nothing at all*: just a flag. This is the cheapest and most common win.
* **Raw fallback**: if a page does not get smaller (random data), PageForge stores it as is rather than wasting time.

## Why operating systems compress memory

When RAM is full, the OS has to put some pages somewhere else. The options:

| Where | Time to get one 4 KB page back |
|---|---|
| Hard disk | ~5,000–10,000 µs |
| SSD swap file | ~50–100 µs |
| **Compressed in RAM (LZ4)** | **~2 µs** (measured in PageForge) |

So compressing a page and keeping it in RAM is much faster than writing it to disk, and it still frees most of the memory. That is why **Windows 10+** (the "System and compressed memory" process), **macOS** (since 10.9) and **Linux** (zram and zswap) all do it.

## The trade-off PageForge measures

The *Compression on vs off* benchmark runs the same workload twice:

* **LZ4 on:** evicted pages take 3.1 MB.
* **LZ4 off (raw copies):** evicted pages take 14.0 MB.

That is **78% less memory** for about **24% more runtime**, because every eviction now spends ~2 µs compressing and every major fault ~2 µs decompressing.

## Why LZ4 and not ZIP?

ZIP (DEFLATE), gzip or zstd at high levels compress tighter but are several times slower. A page fault has to be fast: the program is frozen until the page is back. LZ4 was designed for exactly this: several GB/s per core, with a ratio that is good enough. Linux zram defaults to LZ4 or zstd for the same reason.

## Where it is in the code

`engine/src/vm/store.cpp`: `is_zero_page` (line 10), `PageStore::put` (line 27) compresses, `PageStore::take` (line 65) decompresses. The LZ4 library itself is in `engine/third_party/lz4`.
