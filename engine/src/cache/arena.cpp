#include "cache/arena.hpp"

#include <cstring>
#include <stdexcept>

namespace pf {

namespace {

// Size classes: 16..128 in steps of 16, then ~25% steps rounded to 16 bytes.
const std::vector<std::size_t>& classes() {
    static const std::vector<std::size_t> c = [] {
        std::vector<std::size_t> v;
        for (std::size_t s = 16; s <= 128; s += 16) v.push_back(s);
        while (v.back() < Arena::kSmallMax) {
            std::size_t s = (v.back() * 5 / 4 + 15) / 16 * 16;
            v.push_back(s < Arena::kSmallMax ? s : Arena::kSmallMax);
        }
        return v;
    }();
    return c;
}

std::size_t round_pages(std::size_t n) {
    const std::size_t ps = page_size();
    return (n + ps - 1) / ps * ps;
}

}  // namespace

Arena::Arena(Memory& mem) : mem_(mem), base_(mem.base()), cap_(mem.capacity()) {
    small_free_.resize(classes().size());
}

std::size_t Arena::class_of(std::size_t n) {
    const auto& c = classes();
    std::size_t lo = 0, hi = c.size() - 1;
    while (lo < hi) {  // first class >= n
        std::size_t mid = (lo + hi) / 2;
        if (c[mid] >= n) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

std::size_t Arena::block_size(std::size_t n) {
    if (n == 0) n = 1;
    return n <= kSmallMax ? classes()[class_of(n)] : round_pages(n);
}

std::uint64_t Arena::bump(std::size_t n, std::size_t align) {
    std::size_t at = (top_ + align - 1) / align * align;
    if (at + n > cap_) return kNone;
    top_ = at + n;
    mem_.prepare(at, n);  // commit in one call if RAM is plentiful
    return at;
}

std::uint64_t Arena::alloc(std::size_t n, bool grow) {
    if (n == 0) n = 1;
    if (n <= kSmallMax) {
        const std::size_t ci = class_of(n);
        const std::size_t bs = classes()[ci];
        auto& fl = small_free_[ci];
        if (!fl.empty()) {
            const std::uint64_t off = fl.back();
            fl.pop_back();
            free_ -= bs;
            live_ += bs;
            return off;
        }
        if (chunk_pos_ + bs > chunk_end_) {
            if (!grow) return kNone;
            const std::uint64_t c = bump(kChunk, page_size());
            if (c == kNone) return kNone;
            // The unused tail of the old chunk is simply lost (< 32 KB).
            chunk_pos_ = c;
            chunk_end_ = c + kChunk;
        }
        const std::uint64_t off = chunk_pos_;
        chunk_pos_ += bs;
        live_ += bs;
        return off;
    }
    const std::size_t bytes = round_pages(n);
    auto it = by_size_.lower_bound(bytes);  // best fit
    if (it != by_size_.end()) {
        const std::uint64_t off = it->second;
        const std::size_t have = it->first;
        drop_run(runs_.find(off));
        if (have > bytes) add_run(off + bytes, have - bytes);  // split
        free_ -= have;  // add_run counted the remainder again
        live_ += bytes;
        mem_.prepare(off, bytes);
        return off;
    }
    if (!grow) return kNone;
    const std::uint64_t off = bump(bytes, page_size());
    if (off == kNone) return kNone;
    live_ += bytes;
    return off;
}

void Arena::free(std::uint64_t off, std::size_t n) {
    if (n == 0) n = 1;
    if (n <= kSmallMax) {
        const std::size_t ci = class_of(n);
        const std::size_t bs = classes()[ci];
        // Zero it: a page whose blocks are all free becomes an all-zero page,
        // which the store keeps for free, and half-empty pages compress better.
        std::memset(base_ + off, 0, bs);
        small_free_[ci].push_back(off);
        live_ -= bs;
        free_ += bs;
        return;
    }
    const std::size_t bytes = round_pages(n);
    mem_.discard(off, bytes);  // RAM and compressed copy are released right away
    live_ -= bytes;
    add_run(off, bytes);
}

void Arena::drop_run(std::map<std::uint64_t, std::size_t>::iterator it) {
    auto r = by_size_.equal_range(it->second);
    for (auto j = r.first; j != r.second; ++j)
        if (j->second == it->first) {
            by_size_.erase(j);
            break;
        }
    runs_.erase(it);
}

// Adds a free page run, merging it with free neighbours; a run that ends at
// the bump pointer gives that address space back instead.
void Arena::add_run(std::uint64_t off, std::size_t bytes) {
    free_ += bytes;
    auto next = runs_.find(off + bytes);
    if (next != runs_.end()) {
        bytes += next->second;
        drop_run(next);
    }
    auto prev = runs_.lower_bound(off);
    if (prev != runs_.begin()) {
        --prev;
        if (prev->first + prev->second == off) {
            off = prev->first;
            bytes += prev->second;
            drop_run(prev);
        }
    }
    if (off + bytes == top_) {
        top_ = off;
        free_ -= bytes;
        return;
    }
    runs_.emplace(off, bytes);
    by_size_.emplace(bytes, off);
}

}  // namespace pf
