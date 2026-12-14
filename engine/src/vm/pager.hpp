// PageForge pager: a user-space virtual memory manager driven by REAL page faults.
//
//  * A region of virtual address space is reserved with PAGE_NOACCESS.
//  * Only `frames` pages of it may be committed (backed by RAM) at once: this
//    is the RAM budget.
//  * Touching a page that is not resident raises a hardware page fault. Windows
//    turns it into an EXCEPTION_ACCESS_VIOLATION, which our vectored exception
//    handler (VEH) catches. The handler makes the page resident (committing it
//    and decompressing its old contents) and resumes the faulting instruction.
//  * When the budget is full, a replacement policy picks a victim page, which
//    is compressed into the store and decommitted (its RAM is given back).
#pragma once
#include "common.hpp"
#include "vm/bounded_queue.hpp"
#include "vm/policy.hpp"
#include "vm/store.hpp"

#include <array>
#include <atomic>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace pf {

enum class PageState : std::uint8_t {
    Untouched = 0,  // never used: no RAM, no stored copy
    Resident,       // in RAM, read/write
    RefCleared,     // in RAM but access revoked so the next touch sets the reference bit (minor fault)
    Evicting,       // being compressed and removed from RAM
    Compressed,     // not in RAM, compressed copy in the store
    Zero,           // not in RAM, was all zeros: stored as nothing
    FaultingIn,     // being brought back into RAM
};
char state_char(PageState s);

struct PagerConfig {
    std::size_t num_pages = 4096;
    std::size_t frames = 512;          // RAM budget in pages
    PolicyKind policy = PolicyKind::Clock;
    bool compress = true;              // false: evicted pages are stored raw (baseline)
    bool sabotage = false;             // skip the "make read-only first" eviction step
    unsigned race_window_us = 0;       // sabotage: widen the window between snapshot and decommit
    bool allow_tiny_budget = false;    // Belady demo: allow fewer than kMinFrames
    int compressor_threads = 0;        // 0 = synchronous eviction only (deterministic)
    double low_watermark = 0.05;       // wake kswapd when free frames drop below this fraction
    double high_watermark = 0.12;      // kswapd frees frames until this fraction is free
    std::uint32_t seed = 42;

    // ---- optimizations (all off = the original "v1" pager) ----
    std::size_t evict_batch = 1;       // victims evicted per direct reclaim; neighbours share syscalls
    bool prefetch = false;             // fault-around: on in-order faults, bring in the next pages too
    std::size_t prefetch_max = 32;     // largest prefetch window (pages)
    bool skip_incompressible = false;  // remember pages LZ4 could not shrink; store them raw next time
    // Self-tuning RAM limit (page-fault frequency, PFF). `frames` is then the
    // CAP; the pager uses as few frames as it can while the time lost to
    // faults stays between pff_low and pff_high.
    bool auto_tune = false;
    double pff_high = 0.20;            // grow the limit when faults cost more than 20% of the time
    double pff_low = 0.05;             // shrink it when they cost less than 5%
    std::size_t min_frames = 0;        // floor for auto_tune (0 = max(8, cap/64))
    int tune_interval_ms = 100;        // one measurement window (shorter = noisier)
};

constexpr std::size_t kMinFrames = 8;   // textbook "minimum number of frames"
constexpr int kLivelockExitCode = 86;

struct LatencyHistogram {
    static constexpr std::size_t kBuckets = 400;   // 0.5 us wide buckets up to 200 us
    static constexpr double kWidthUs = 0.5;
    std::array<std::atomic<std::uint64_t>, kBuckets + 1> b{};  // last bucket = overflow
    void record(double us);
    double percentile(double p) const;
    std::uint64_t count() const;
    void reset();
};

struct PagerStats {
    std::atomic<std::uint64_t> major_faults{0};      // page brought into RAM
    std::atomic<std::uint64_t> minor_faults{0};      // reference-bit fault, page already in RAM
    std::atomic<std::uint64_t> write_faults{0};
    std::atomic<std::uint64_t> evictions{0};
    std::atomic<std::uint64_t> direct_reclaims{0};   // faulting thread had to evict itself
    std::atomic<std::uint64_t> async_evictions{0};   // done by the compressor pool
    std::atomic<std::uint64_t> evict_waits{0};       // a thread touched a page mid-eviction and waited
    std::atomic<std::uint64_t> major_fault_ns{0};
    std::atomic<std::uint64_t> prefetched{0};        // pages brought in ahead of time by fault-around
    std::atomic<std::uint64_t> batch_evictions{0};   // evict_many() calls that handled >1 page
    std::atomic<std::uint64_t> tune_grows{0};
    std::atomic<std::uint64_t> tune_shrinks{0};
    std::atomic<std::uint64_t> tune_rejects{0};      // grows undone because they did not reduce fault time
    LatencyHistogram latency;                        // major fault handler latency
};

class Pager {
public:
    explicit Pager(const PagerConfig& cfg);
    ~Pager();
    Pager(const Pager&) = delete;
    Pager& operator=(const Pager&) = delete;

    std::uint8_t* base() const { return base_; }
    std::uint8_t* page_addr(std::size_t page) const { return base_ + page * page_size(); }
    std::size_t num_pages() const { return cfg_.num_pages; }
    std::size_t frames() const { return limit_.load(std::memory_order_relaxed); }  // current RAM limit
    std::size_t cap() const { return cap_.load(std::memory_order_relaxed); }  // most frames allowed right now
    // Automatic mode: the RAM the computer can spare changed. Lowers (evicting
    // at once) or raises the frame cap; the tuner works below it.
    void set_cap(std::size_t frames);
    // Plenty of RAM: commit the whole region up front so the program runs with
    // zero page faults until memory gets tight. Call before first use.
    void prefault_all();
    // Commit pages [first, first+count) that were never used, as long as there
    // is no memory pressure and the limit allows: a growing heap calls this so
    // its fresh pages do not fault one by one. Returns pages committed.
    std::size_t prefault_range(std::size_t first, std::size_t count);
    // The program no longer needs pages [first, first+count): drop them from RAM
    // and from the compressed store (like madvise(MADV_DONTNEED)). The next
    // touch sees a zero page. Only the thread that owns the pages may call it.
    void discard(std::size_t first, std::size_t count);
    // Closes gaps between compressed pages and gives the RAM back, if there is
    // enough to gain. Runs beside the program; call it from one thread only.
    void compact_store();
    double fault_time_fraction() const { return last_frac_.load(std::memory_order_relaxed); }                                    // largest allowed limit
    const PagerConfig& config() const { return cfg_; }

    PageState state(std::size_t page) const {
        return static_cast<PageState>(states_[page].load(std::memory_order_relaxed));
    }
    std::size_t committed() const { return committed_.load(std::memory_order_relaxed); }
    PagerStats& stats() { return stats_; }
    PageStore& store() { return store_; }

    // Snapshot of the policy's frame order and Clock hand (takes the lock briefly).
    void snapshot_frames(std::vector<std::int64_t>& frames, std::int64_t& hand);

    // Compressor pool telemetry.
    std::size_t queue_depth();
    std::size_t queue_capacity() const;
    int busy_compressors() const { return busy_workers_.load(std::memory_order_relaxed); }
    std::uint64_t queue_producer_waits() const;

    // Workload threads call this once before touching the region (warms TLS).
    static void register_thread();
    // Same, and declares the pages [lo, hi) as owned by this thread: only those
    // pages may be prefetched (another thread could read a prefetched page
    // before its contents are restored).
    static void register_thread(std::size_t lo, std::size_t hi);

    // Ask the pager to stop background threads (also done by the destructor).
    void stop_background();

private:
    static LONG CALLBACK veh_entry(PEXCEPTION_POINTERS info);
    LONG handle_fault(EXCEPTION_POINTERS* info);

    void set_state(std::size_t page, PageState s) {
        states_[page].store(static_cast<std::uint8_t>(s), std::memory_order_relaxed);
    }
    // Must hold lock_. Marks the victim Evicting and removes it from the policy.
    PageState begin_evict_locked(std::uint32_t page);
    // Called WITHOUT lock_. Runs the eviction protocol and finalizes under lock_.
    void evict_page(std::uint32_t page, PageState prev);
    // Evicts several victims; contiguous runs share one VirtualProtect and one
    // VirtualFree call. Called WITHOUT lock_.
    struct Victim { std::uint32_t page; PageState prev; };
    void evict_many(std::vector<Victim>& vs);
    bool should_compress(std::uint32_t page);
    void note_stored(std::uint32_t page, const StoredPage& sp, bool tried);
    void tuner_loop();
    void evict_down_to(std::size_t target);  // called WITHOUT lock_
    void on_ref_cleared(std::uint32_t page);  // Clock hook, lock_ held
    void maybe_wake_kswapd_locked();

    // kswapd + compressor pool (kswapd.cpp)
    void start_background();
    void kswapd_loop();
    void compressor_loop();

    PagerConfig cfg_;
    std::uint8_t* base_ = nullptr;
    std::size_t region_bytes_ = 0;
    std::unique_ptr<std::atomic<std::uint8_t>[]> states_;
    // Where each evicted page's copy is: a two-level table, like a hardware
    // page table. A leaf exists only once one of its pages has been evicted, so
    // reserving a huge region costs almost nothing. lock_ protects it.
    static constexpr std::size_t kLeafPages = 1024;
    std::vector<std::unique_ptr<StoredPage[]>> stored_;
    StoredPage take_stored(std::size_t page) {  // returns the entry and clears it
        StoredPage* leaf = stored_[page / kLeafPages].get();
        return leaf ? std::exchange(leaf[page % kLeafPages], StoredPage{}) : StoredPage{};
    }
    void set_stored(std::size_t page, const StoredPage& sp) {
        auto& leaf = stored_[page / kLeafPages];
        if (!leaf) leaf = std::make_unique<StoredPage[]>(kLeafPages);
        leaf[page % kLeafPages] = sp;
    }
    std::unique_ptr<Policy> policy_;
    PageStore store_;
    PagerStats stats_;

    SRWLOCK lock_ = SRWLOCK_INIT;                    // protects policy, stored_, state transitions
    CONDITION_VARIABLE changed_ = CONDITION_VARIABLE_INIT;  // signalled when an eviction/fault-in finishes
    std::atomic<std::size_t> committed_{0};          // pages currently holding a RAM frame
    std::atomic<std::size_t> limit_{0};              // current RAM limit (== cfg_.frames unless auto_tune)
    std::unique_ptr<std::atomic<std::uint8_t>[]> raw_hint_;  // per page: evictions left before retrying LZ4
    std::atomic<std::size_t> cap_{0};               // frame cap (memory pressure); limit_ <= cap_
    std::atomic<bool> cap_changed_{false};
    std::thread tuner_;
    std::atomic<bool> tuner_stop_{false};
    std::atomic<double> last_frac_{0};               // fault-time fraction in the last tuner interval
    std::size_t evicting_ = 0;                       // pages in Evicting (frames that will free soon)
    PVOID veh_handle_ = nullptr;

    struct EvictJob { std::uint32_t page; PageState prev; bool stop; };
    std::unique_ptr<BoundedQueue<EvictJob>> queue_;
    std::vector<std::thread> workers_;
    std::thread kswapd_;
    HANDLE kswapd_wake_ = nullptr;
    std::atomic<bool> stop_{false};
    std::atomic<int> busy_workers_{0};
    bool background_running_ = false;
};

// Busy-wait for very short intervals (Sleep() is ~1 ms granular).
void precise_delay_us(unsigned us);

}  // namespace pf
