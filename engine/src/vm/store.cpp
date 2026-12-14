#include "vm/store.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "lz4.h"

namespace pf {

namespace {
struct SrwGuard {
    explicit SrwGuard(SRWLOCK& l) : l_(l) { AcquireSRWLockExclusive(&l_); }
    ~SrwGuard() { ReleaseSRWLockExclusive(&l_); }
    SRWLOCK& l_;
};
}  // namespace

bool is_zero_page(const void* page) {
    const auto* w = static_cast<const std::uint64_t*>(page);
    const std::size_t n = page_size() / sizeof(std::uint64_t);
    for (std::size_t i = 0; i < n; ++i)
        if (w[i]) return false;
    return true;
}

// ---------------------------------------------------------------- BlockPool

BlockPool::~BlockPool() {
    for (auto& s : spans_) VirtualFree(s.second->base, 0, MEM_RELEASE);
    for (auto* b : spare_) VirtualFree(b, 0, MEM_RELEASE);
    for (auto* c : chunks_) VirtualFree(c, 0, MEM_RELEASE);
}

void* BlockPool::alloc_page_locked() {
    if (!idle_.empty()) {
        void* p = idle_.back();
        idle_.pop_back();
        return p;
    }
    if (gone_.empty()) {
        auto* c = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kPageChunk, MEM_RESERVE, PAGE_NOACCESS));
        if (!c) throw std::bad_alloc();
        chunks_.push_back(c);
        for (std::size_t off = kPageChunk; off > 0; off -= kPage) gone_.push_back(c + off - kPage);
    }
    void* p = gone_.back();
    if (!VirtualAlloc(p, kPage, MEM_COMMIT, PAGE_READWRITE)) throw std::bad_alloc();
    gone_.pop_back();
    held_.fetch_add(kPage, std::memory_order_relaxed);
    return p;
}

void BlockPool::free_page_locked(void* p) {
    if (idle_.size() < kMaxIdle) {
        idle_.push_back(p);
        return;
    }
    VirtualFree(p, kPage, MEM_DECOMMIT);
    gone_.push_back(p);
    held_.fetch_sub(kPage, std::memory_order_relaxed);
}

void* BlockPool::alloc(std::size_t n) {
    if (n == 0) n = 1;
    if (n > kClasses * kStep) throw std::bad_alloc();
    const std::size_t cls = (n - 1) / kStep;
    SrwGuard g(lock_);
    if (cls == kClasses - 1) return alloc_page_locked();
    if (open_[cls].empty()) {
        std::uint8_t* base = nullptr;
        if (!spare_.empty()) {
            base = spare_.back();
            spare_.pop_back();
        } else {
            base = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kSpan, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!base) throw std::bad_alloc();
            held_.fetch_add(kSpan, std::memory_order_relaxed);
        }
        auto s = std::make_unique<Span>();
        s->base = base;
        s->cls = static_cast<std::uint16_t>(cls);
        const auto key = reinterpret_cast<std::uintptr_t>(base);
        open_[cls].insert({key, s.get()});
        spans_[key] = std::move(s);
    }
    Span* s = open_[cls].begin()->second;
    std::size_t slot;
    if (s->free_head != kNone) {
        slot = s->free_head;
        std::memcpy(&s->free_head, s->base + slot * (cls + 1) * kStep, sizeof s->free_head);
    } else {
        slot = s->fresh++;
    }
    if (++s->used == slots(cls)) open_[cls].erase(open_[cls].begin());  // full
    return s->base + slot * (cls + 1) * kStep;
}

void BlockPool::free(void* p, std::size_t n) {
    if (!p) return;
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    const std::uintptr_t key = a & ~static_cast<std::uintptr_t>(kSpan - 1);
    SrwGuard g(lock_);
    if (n > (kClasses - 1) * kStep) return free_page_locked(p);
    auto it = spans_.find(key);
    if (it == spans_.end()) FatalAppExitA(0, "PageForge: freed a block the store does not own");
    Span* s = it->second.get();
    const bool was_full = s->used == slots(s->cls);
    std::memcpy(p, &s->free_head, sizeof s->free_head);
    s->free_head = static_cast<std::uint16_t>((a - key) / ((s->cls + 1u) * kStep));
    if (--s->used == 0) {
        if (!was_full) open_[s->cls].erase({key, s});
        if (spare_.size() < kMaxSpare) {
            spare_.push_back(s->base);
        } else {
            VirtualFree(s->base, 0, MEM_RELEASE);
            held_.fetch_sub(kSpan, std::memory_order_relaxed);
        }
        spans_.erase(it);
    } else if (was_full && !s->closing) {
        open_[s->cls].insert({key, s});
    }
}

std::size_t BlockPool::begin_compact() {
    SrwGuard g(lock_);
    std::vector<Span*> picked;
    std::vector<Span*> v;
    for (std::size_t cls = 0; cls + 1 < kClasses; ++cls) {
        if (open_[cls].size() < 2) continue;
        v.clear();
        std::size_t room = 0, moving = 0;
        for (auto& o : open_[cls]) {
            v.push_back(o.second);
            room += slots(cls) - o.second->used;
        }
        std::sort(v.begin(), v.end(), [](const Span* a, const Span* b) { return a->used < b->used; });
        for (Span* s : v) {  // emptiest first, while the rest can take its blocks
            room -= slots(cls) - s->used;
            moving += s->used;
            if (moving > room) break;
            picked.push_back(s);
        }
    }
    const std::size_t gain = picked.size() * kSpan;
    if (gain < std::max<std::size_t>(512 << 10, held_.load(std::memory_order_relaxed) / 32)) return 0;
    for (Span* s : picked) {
        const auto key = reinterpret_cast<std::uintptr_t>(s->base);
        s->closing = true;
        open_[s->cls].erase({key, s});
        closing_.push_back(key);
    }
    return gain;
}

void* BlockPool::relocate(void* p, std::size_t n) {
    if (n > (kClasses - 1) * kStep) return p;  // whole pages leave no gaps
    const std::uintptr_t key = reinterpret_cast<std::uintptr_t>(p) & ~static_cast<std::uintptr_t>(kSpan - 1);
    {
        SrwGuard g(lock_);
        auto it = spans_.find(key);
        if (it == spans_.end() || !it->second->closing) return p;
    }
    void* q = alloc(n);  // never from a closing span
    std::memcpy(q, p, n);
    free(p, n);
    return q;
}

void BlockPool::end_compact() {
    SrwGuard g(lock_);
    for (std::uintptr_t key : closing_) {  // blocks in transit kept some spans alive: reopen those
        auto it = spans_.find(key);
        if (it == spans_.end() || !it->second->closing) continue;
        Span* s = it->second.get();
        s->closing = false;
        if (s->used < slots(s->cls)) open_[s->cls].insert({key, s});
    }
    closing_.clear();
}

// ---------------------------------------------------------------- PageStore

PageStore::PageStore(bool compress) : compress_(compress) {}

StoredPage PageStore::put(const void* page, bool try_compress) {
    StoredPage sp;
    const std::size_t ps = page_size();
    if (is_zero_page(page)) {
        sp.zero = true;
        zero_pages.fetch_add(1, std::memory_order_relaxed);
        return sp;
    }
    if (compress_ && !try_compress) skipped_compress.fetch_add(1, std::memory_order_relaxed);
    if (compress_ && try_compress) {
        // Worst case LZ4 output for 4 KiB is ~4.1 KiB; use a stack buffer.
        char tmp[LZ4_COMPRESSBOUND(4096)];
        std::int64_t t0 = qpc_now();
        int n = LZ4_compress_default(static_cast<const char*>(page), tmp, static_cast<int>(ps),
                                     static_cast<int>(sizeof(tmp)));
        compress_ns.fetch_add(static_cast<std::uint64_t>(qpc_to_us(qpc_now() - t0) * 1000.0),
                              std::memory_order_relaxed);
        compress_calls.fetch_add(1, std::memory_order_relaxed);
        if (n > 0 && static_cast<std::size_t>(n) < ps) {
            sp.data = pool_.alloc(static_cast<std::size_t>(n));
            std::memcpy(sp.data, tmp, static_cast<std::size_t>(n));
            sp.size = static_cast<std::uint32_t>(n);
            stored_pages.fetch_add(1, std::memory_order_relaxed);
            stored_bytes.fetch_add(sp.size, std::memory_order_relaxed);
            return sp;
        }
    }
    // Compression disabled, or the page did not shrink: store it raw.
    sp.data = pool_.alloc(ps);
    std::memcpy(sp.data, page, ps);
    sp.size = static_cast<std::uint32_t>(ps);
    sp.raw = true;
    stored_pages.fetch_add(1, std::memory_order_relaxed);
    stored_bytes.fetch_add(sp.size, std::memory_order_relaxed);
    return sp;
}

void PageStore::take(StoredPage& sp, void* dst) {
    if (sp.zero) {
        zero_pages.fetch_sub(1, std::memory_order_relaxed);
    } else if (sp.data) {
        if (sp.raw) {
            std::memcpy(dst, sp.data, page_size());
        } else {
            std::int64_t t0 = qpc_now();
            int n = LZ4_decompress_safe(static_cast<const char*>(sp.data), static_cast<char*>(dst),
                                        static_cast<int>(sp.size), static_cast<int>(page_size()));
            decompress_ns.fetch_add(static_cast<std::uint64_t>(qpc_to_us(qpc_now() - t0) * 1000.0),
                                    std::memory_order_relaxed);
            decompress_calls.fetch_add(1, std::memory_order_relaxed);
            if (n != static_cast<int>(page_size())) {
                // Corrupted store: fail loudly rather than return bad data.
                FatalAppExitA(0, "PageForge: LZ4 decompression failed (store corrupted)");
            }
        }
        stored_pages.fetch_sub(1, std::memory_order_relaxed);
        stored_bytes.fetch_sub(sp.size, std::memory_order_relaxed);
        pool_.free(sp.data, sp.size);
    }
    sp = StoredPage{};
}

void PageStore::drop(StoredPage& sp) {
    if (sp.zero) zero_pages.fetch_sub(1, std::memory_order_relaxed);
    if (sp.data) {
        stored_pages.fetch_sub(1, std::memory_order_relaxed);
        stored_bytes.fetch_sub(sp.size, std::memory_order_relaxed);
        pool_.free(sp.data, sp.size);
    }
    sp = StoredPage{};
}

}  // namespace pf
