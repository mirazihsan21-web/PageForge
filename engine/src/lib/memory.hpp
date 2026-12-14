// pf::Memory: the PageForge library interface.
//
// A program takes its big data from pf::Memory instead of new/malloc and uses
// it like normal memory. There is nothing to switch on or off: PageForge is
// automatic.
//
//   pf::Memory mem(64 << 20);                      // 64 MB of data
//   Record* table = mem.alloc<Record>(1'000'000);
//
// It watches how much RAM the computer can spare (GlobalMemoryStatusEx):
//  * plenty free   -> the whole region is committed up front: plain RAM, zero
//                     page faults, same speed as new/malloc;
//  * RAM gets tight -> it lowers its own RAM cap and compresses the pages the
//                     program is not using (LZ4), prefetches in-order reading,
//                     evicts in batches, and tunes how much it keeps below the cap;
//  * RAM frees up  -> it raises the cap again and pages come back as they are used.
//
// MemMode::Off and MemMode::Fixed exist only to MEASURE PageForge (plain memory
// as the baseline, and a fixed limit for the optimization ladder).
#pragma once
#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "vm/pager.hpp"

namespace pf {

enum class MemMode { Off, Fixed, Auto };
const char* mem_mode_name(MemMode m);
bool parse_mem_mode(const std::string& s, MemMode& out);

struct MemoryOptions {
    MemMode mode = MemMode::Auto;
    std::size_t bytes = 0;          // total data the program will allocate
    std::size_t ram_cap_bytes = 0;  // Fixed only: the RAM limit for pages in RAM
    // Auto: pretend the computer has this much RAM free for us (0 = ask Windows).
    // Used for demos and tests, because a 16 GB laptop is rarely short of RAM.
    std::size_t simulated_free_bytes = 0;
    std::size_t reserve_bytes = 0;  // Auto: RAM to leave for others (0 = max(512 MB, 10%))
    std::size_t max_ram_bytes = 0;  // Auto: never hold more than this in total (0 = no limit)
    std::size_t min_ram_bytes = 0;  // Auto: keep at least this many bytes of pages in RAM (0 = default)
    // Auto: commit the whole region at start when RAM is plentiful (a fixed-size
    // table). A growing heap sets this false and calls prepare() as it grows.
    bool prefault = true;
    PolicyKind policy = PolicyKind::Clock;
    bool compress = true;
    // Overrides for the optimization ladder (-1 / 0 = use the mode's default).
    int prefetch = -1, skip_incompressible = -1, auto_tune = -1;
    std::size_t evict_batch = 0;
};

struct MemoryReport {
    double avg_ram_bytes = 0;   // RAM frames in use + compressed copies, averaged over the run
    double peak_ram_bytes = 0;
    std::uint64_t major_faults = 0, minor_faults = 0, prefetched = 0, evictions = 0;
    std::uint64_t tune_grows = 0, tune_shrinks = 0, tune_rejects = 0, syscalls = 0;
    double compress_ms = 0, decompress_ms = 0;
    std::uint64_t cap_changes = 0;  // Auto: times memory pressure moved the RAM cap
    bool engaged = false;           // Auto: did it ever have to compress?
    double fault_ms = 0;        // time spent inside the fault handler
    std::size_t limit_bytes = 0;
};

class Memory {
public:
    explicit Memory(const MemoryOptions& opt);
    explicit Memory(std::size_t bytes) : Memory(MemoryOptions{MemMode::Auto, bytes}) {}
    ~Memory();
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;

    void* alloc_bytes(std::size_t n, std::size_t align = 64);
    template <class T>
    T* alloc(std::size_t count) {
        return static_cast<T*>(alloc_bytes(sizeof(T) * count, alignof(T) < 64 ? 64 : alignof(T)));
    }

    // Call on the thread that will use the memory (single-threaded programs:
    // once, at start). It lets PageForge prefetch for this thread.
    void register_this_thread();

    MemMode mode() const { return opt_.mode; }
    Pager* pager() { return pager_.get(); }
    std::size_t ram_in_use() const;    // bytes, right now
    std::size_t ram_limit() const;     // bytes, right now
    std::size_t capacity() const { return bytes_; }
    MemoryReport report() const;
    // Auto: RAM budget right now (frames + compressed copies may use this much).
    std::size_t ram_budget() const { return budget_.load(); }
    bool compressing() const { return pager_ && pager_->cap() < pager_->num_pages(); }
    // Auto demo: change the simulated free RAM while the program runs.
    void set_simulated_free(std::size_t bytes);

    // ---- for heaps built on top of Memory (e.g. the cache server's arena) ----
    std::uint8_t* base() const { return base_; }
    // About to use [offset, offset+len) for the first time: commit it now if
    // RAM is plentiful, so it does not fault page by page.
    void prepare(std::size_t offset, std::size_t len);
    // [offset, offset+len) is free again: give the RAM of the whole pages in it
    // back (and drop their compressed copies). Contents become zero.
    void discard(std::size_t offset, std::size_t len);
    // RAM the program uses OUTSIDE this Memory (e.g. an index), counted against
    // max_ram_bytes so the total stays within it.
    void set_external_bytes(std::size_t n) { external_ = n; }
    std::size_t external_bytes() const { return external_.load(); }
    // True when compression alone cannot keep the total within max_ram_bytes:
    // the compressed copies (+ minimum RAM + external) already fill it. The
    // program should free data (e.g. drop least-recently-used cache keys).
    // Free-RAM pressure alone never sets it: that is answered by compression.
    bool must_shed() const { return shed_bytes() > 0; }
    std::size_t shed_bytes() const;       // how far over the budget (0 = fine)
    // Cheap; call after growing. If RAM in use is over the budget (the monitor
    // checks only every 50 ms), tighten the RAM limit now.
    void enforce();
    std::size_t stored_bytes() const;     // compressed copies, bytes
    std::size_t free_ram_bytes() const { return free_ram_.load(); }  // Windows' available RAM, last check
    std::size_t min_ram_frames() const;

private:
    void sampler_loop();
    void monitor_loop();
    std::size_t compute_budget() const;
    std::size_t frames_for(std::size_t budget) const;

    MemoryOptions opt_;
    std::size_t bytes_ = 0;
    std::uint8_t* base_ = nullptr;
    std::size_t used_ = 0;
    std::unique_ptr<Pager> pager_;
    std::thread sampler_, monitor_;
    std::atomic<std::size_t> sim_free_{0}, budget_{0}, external_{0};
    mutable std::atomic<std::size_t> free_ram_{0};  // updated by compute_budget()
    std::atomic<std::uint64_t> cap_changes_{0};
    HANDLE wake_ = nullptr;      // auto-reset event: re-check memory pressure now
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> samples_{0};
    std::atomic<double> sum_ram_{0}, peak_ram_{0};
};

}  // namespace pf
