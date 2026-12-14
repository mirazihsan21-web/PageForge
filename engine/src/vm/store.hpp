// Compressed page store.
//
// Evicted pages live here instead of in RAM frames. We use LZ4 (fast, the same
// family of compressor that Linux zram/zswap use) and a special case for pages
// that are entirely zero: those are stored as *nothing* at all.
//
// Compressed pages live in BlockPool, a small slab allocator made for this job
// (the idea behind zsmalloc, which Linux zram uses). A general-purpose heap
// fragments badly here: every fault frees one odd-sized block and every
// eviction allocates another, and the heap ends up holding far more RAM than
// the data in it.
#pragma once
#include "common.hpp"
#include <atomic>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

namespace pf {

struct StoredPage {
    void* data = nullptr;       // nullptr for zero pages
    std::uint32_t size = 0;     // stored (compressed) size in bytes
    bool zero = false;
    bool raw = false;           // stored uncompressed (compression disabled or no gain)
};

// Blocks of 1..4096 bytes. Sizes are rounded up to a multiple of 64; each size
// class carves its blocks out of 64 KB spans. A span whose last block is freed
// goes back to Windows. Whole pages (data that did not compress) bypass the
// spans and are committed and returned one by one. Thread-safe.
class BlockPool {
public:
    BlockPool() = default;
    ~BlockPool();
    BlockPool(const BlockPool&) = delete;
    BlockPool& operator=(const BlockPool&) = delete;

    void* alloc(std::size_t n);  // throws std::bad_alloc
    void free(void* p, std::size_t n);  // n = the size passed to alloc
    // RAM taken from Windows: the blocks in use plus every kind of waste.
    std::size_t held_bytes() const { return held_.load(std::memory_order_relaxed); }

    // Compaction (as in zsmalloc). When the mix of sizes changes, spans of the
    // old sizes stay half empty. begin_compact() picks the emptiest spans whose
    // blocks fit into the gaps of the others and closes them to new blocks;
    // it returns the RAM that emptying them frees, or 0 (nothing started) if
    // that is not worth the work. The caller then offers every block it owns to
    // relocate(), which returns the block's new address (or the same one), and
    // calls end_compact(). One compaction at a time.
    std::size_t begin_compact();
    void* relocate(void* p, std::size_t n);
    void end_compact();

private:
    static constexpr std::size_t kStep = 64, kClasses = 4096 / kStep;
    static constexpr std::size_t kSpan = 64 << 10;  // VirtualAlloc hands out 64 KB-aligned addresses
    static constexpr std::size_t kMaxSpare = 4;
    static constexpr std::size_t kPage = 4096, kPageChunk = 1 << 20, kMaxIdle = 64;
    static constexpr std::uint16_t kNone = 0xFFFF;
    struct Span {
        std::uint8_t* base = nullptr;
        std::uint16_t cls = 0, used = 0;
        std::uint16_t fresh = 0;          // slots never handed out start here
        std::uint16_t free_head = kNone;  // freed slots, linked through their first bytes
        bool closing = false;             // being emptied by a compaction; not in open_
    };
    static std::size_t slots(std::size_t cls) { return kSpan / ((cls + 1) * kStep); }

    void* alloc_page_locked();
    void free_page_locked(void* p);

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<void*> chunks_;  // address space reserved for whole pages
    std::vector<void*> idle_;    // free and still committed (at most kMaxIdle, for quick reuse)
    std::vector<void*> gone_;    // free and returned to Windows
    std::unordered_map<std::uintptr_t, std::unique_ptr<Span>> spans_;  // by base address
    // Spans with room, lowest address first: filling the same few spans lets
    // the others drain and be returned.
    std::set<std::pair<std::uintptr_t, Span*>> open_[kClasses];
    std::vector<std::uintptr_t> closing_;  // spans picked by begin_compact()
    std::vector<std::uint8_t*> spare_;  // a few empty spans kept to avoid VirtualAlloc churn
    std::atomic<std::size_t> held_{0};
};

class PageStore {
public:
    explicit PageStore(bool compress);
    PageStore(const PageStore&) = delete;
    PageStore& operator=(const PageStore&) = delete;

    // Copies `page` (page_size() bytes) into the store. With try_compress =
    // false the LZ4 attempt is skipped (the caller knows the page did not
    // shrink last time).
    StoredPage put(const void* page, bool try_compress = true);
    // Restores a stored page into `dst` (which must be committed & writable)
    // and frees the stored copy. Zero pages need no work: freshly committed
    // memory is already zero-filled by the OS.
    void take(StoredPage& sp, void* dst);
    void drop(StoredPage& sp);

    bool compress_enabled() const { return compress_; }
    std::size_t begin_compact() { return pool_.begin_compact(); }
    void end_compact() { pool_.end_compact(); }
    // The caller must own sp (hold the lock that protects its table entry).
    void relocate(StoredPage& sp) {
        if (sp.data && !sp.raw) sp.data = pool_.relocate(sp.data, sp.size);
    }
    // RAM the store really occupies (stored_bytes plus rounding and gaps).
    std::size_t held_bytes() const { return pool_.held_bytes(); }

    // Live statistics for the dashboard.
    std::atomic<std::uint64_t> stored_pages{0};   // non-zero pages currently stored
    std::atomic<std::uint64_t> zero_pages{0};     // zero pages currently stored
    std::atomic<std::uint64_t> stored_bytes{0};   // bytes held for non-zero pages
    std::atomic<std::uint64_t> compress_ns{0};    // total time spent compressing
    std::atomic<std::uint64_t> decompress_ns{0};  // total time spent decompressing
    std::atomic<std::uint64_t> compress_calls{0};
    std::atomic<std::uint64_t> decompress_calls{0};
    std::atomic<std::uint64_t> skipped_compress{0};  // LZ4 attempts avoided by the incompressible hint

private:
    bool compress_;
    BlockPool pool_;
};

bool is_zero_page(const void* page);

}  // namespace pf
