// Arena: a malloc/free-style allocator that lives INSIDE a pf::Memory region.
//
// The cache stores every value here, so values are paged (and compressed when
// RAM is tight) by PageForge. Bookkeeping (free lists) lives in ordinary
// memory, so freeing a block never has to touch - and fault in - its page.
//
//  * small blocks (<= 32 KB): size classes 16, 32, ... 128, then +25% steps,
//    carved from 256 KB chunks; freed blocks go to their class's free list.
//  * large blocks: whole pages. A freed large block is DISCARDED: its RAM and
//    compressed copy are dropped at once (like madvise(MADV_DONTNEED)). Free
//    runs that touch are merged, and a run at the top lowers the bump pointer,
//    so growing and shrinking values do not fragment the address space.
//  * fresh space comes from a bump pointer; Memory::prepare() commits it in
//    one call when RAM is plentiful, so new pages do not fault one by one.
//
// Single-threaded: only the cache's data thread uses it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "lib/memory.hpp"

namespace pf {

class Arena {
public:
    static constexpr std::uint64_t kNone = ~0ull;
    static constexpr std::size_t kSmallMax = 32 * 1024;
    static constexpr std::size_t kChunk = 256 * 1024;

    explicit Arena(Memory& mem);

    // A block of at least n bytes (n >= 1). With grow = false only recycled
    // blocks are used (the caller is over its memory budget). kNone if none.
    std::uint64_t alloc(std::size_t n, bool grow = true);
    // n must be the size passed to alloc().
    void free(std::uint64_t off, std::size_t n);
    std::uint8_t* ptr(std::uint64_t off) const { return base_ + off; }

    // Size of the block alloc(n) hands out (two values with the same block
    // size can replace each other in place).
    static std::size_t block_size(std::size_t n);

    std::size_t large_free_runs() const { return runs_.size(); }
    std::size_t live_bytes() const { return live_; }        // blocks in use
    std::size_t free_bytes() const { return free_; }        // recycled, waiting for reuse
    std::size_t high_water() const { return top_; }         // bump pointer
    std::size_t capacity() const { return cap_; }

private:
    static std::size_t class_of(std::size_t n);
    std::uint64_t bump(std::size_t n, std::size_t align);
    void add_run(std::uint64_t off, std::size_t bytes);
    void drop_run(std::map<std::uint64_t, std::size_t>::iterator it);

    Memory& mem_;
    std::uint8_t* base_;
    std::size_t cap_;
    std::size_t top_ = 0;          // page aligned
    std::size_t chunk_pos_ = 0, chunk_end_ = 0;
    std::size_t live_ = 0, free_ = 0;
    std::vector<std::vector<std::uint64_t>> small_free_;   // per size class
    std::map<std::uint64_t, std::size_t> runs_;            // free page runs: offset -> bytes
    std::multimap<std::size_t, std::uint64_t> by_size_;    // the same runs: bytes -> offset
};

}  // namespace pf
