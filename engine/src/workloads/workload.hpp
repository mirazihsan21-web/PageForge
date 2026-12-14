// Workloads: deterministic memory-access patterns that run inside the pager's
// region and touch REAL memory (so they cause real page faults).
//
// Every write is a checked increment: each thread keeps, in ordinary memory,
// the value it expects to find. If a value read back from the region differs,
// a write was lost (that is what sabotage mode provokes) and the page is
// flagged as corrupted, live.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vm/pager.hpp"

namespace pf {

enum class WorkloadKind { Seq, Random, HotCold, Phase, Belady, RowMajor, ColMajor };

const char* workload_name(WorkloadKind k);
bool parse_workload(const std::string& s, WorkloadKind& out);

struct WorkloadConfig {
    WorkloadKind kind = WorkloadKind::HotCold;
    std::size_t num_pages = 4096;      // pages the workload uses (<= pager pages)
    std::uint64_t accesses = 200000;   // per thread (ignored by belady / locality)
    int threads = 1;                   // each thread owns a contiguous slice of pages
    double write_ratio = 0.3;
    std::uint32_t seed = 7;
    double hot_fraction = 0.2;         // hotcold: 20% of pages ...
    double hot_probability = 0.8;      // ... receive 80% of accesses
    std::size_t phase_pages = 256;     // phase: working-set window size
    std::uint64_t phase_length = 20000; // phase: accesses before the window moves
    std::size_t locality_cols = 64;    // locality: elements touched per row (one row = one page)
    bool init_data = true;             // fill pages with structured, compressible data first
};

struct Access {
    std::uint32_t page;
    std::uint32_t slot;   // 8-byte slot within the page
    bool write;
};

// Single-thread page reference string (for offline OPT / policy simulation).
std::vector<std::uint32_t> workload_trace(const WorkloadConfig& cfg);

// Deterministic initial content of slot `slot` of page `page` (records with a
// counter, id, category and a short name: realistic, compressible data).
std::uint64_t initial_value(std::uint32_t page, std::uint32_t slot);
bool page_starts_zero(std::uint32_t page);

struct RunResult {
    std::uint64_t accesses = 0;
    double init_ms = 0, run_ms = 0;
    std::uint64_t corruptions = 0;
    std::uint64_t major_faults = 0, minor_faults = 0, evictions = 0, direct_reclaims = 0;
    std::uint64_t async_evictions = 0, evict_waits = 0;
};

class WorkloadRunner {
public:
    WorkloadRunner(Pager& pager, const WorkloadConfig& cfg);

    void init();       // fill the region with initial data (multi-threaded by owner)
    RunResult run();   // run the access pattern; returns deltas for the run phase only

    // Optional per-access callback (Belady step-through). Single thread only.
    std::function<void(std::uint64_t index, const Access& a, bool faulted)> on_access;

    // Live state read by telemetry.
    std::atomic<std::uint64_t> accesses_done{0};
    std::atomic<std::uint64_t> corruptions{0};
    std::atomic<int> phase{0};  // 0 = idle, 1 = init, 2 = run, 3 = done
    std::vector<std::uint32_t> corrupt_pages() const;
    double init_ms() const { return init_ms_; }

    std::atomic<bool> cancel{false};

private:
    void thread_body(int tid, RunResult* local);
    void init_slice(std::size_t lo, std::size_t hi);

    Pager& pager_;
    WorkloadConfig cfg_;
    std::size_t slots_per_page_;
    std::vector<std::uint64_t> expected_;     // expected value of every slot (ordinary memory)
    std::unique_ptr<std::atomic<std::uint8_t>[]> corrupt_;  // per page, read live by telemetry
    double init_ms_ = 0;
};

}  // namespace pf
