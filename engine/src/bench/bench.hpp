// Benchmarks and the Advisor.
#pragma once
#include <string>
#include <vector>

#include "vm/pager.hpp"
#include "workloads/workload.hpp"

namespace pf {

struct RunSummary {
    RunResult r;
    std::uint64_t stored_bytes = 0, stored_pages = 0, zero_pages = 0;
    double p50_us = 0, p99_us = 0;
    double compress_us_avg = 0, decompress_us_avg = 0;
};

// Create a pager, initialise the workload's data, run it, and summarise.
RunSummary run_once(const PagerConfig& pc, const WorkloadConfig& wc);

// One cell of the policy x budget grid.
struct GridPoint {
    PolicyKind policy;
    std::size_t frames;
    double run_ms;
    std::uint64_t faults;
};

struct Advice {
    bool ok = false;
    PolicyKind best = PolicyKind::Clock;
    std::size_t recommended_frames = 0;  // smallest budget capturing (1-slack) of the possible speed-up
    std::size_t max_frames = 0;
    double ram_saving = 0;               // 1 - recommended/max
    double slowdown = 0;                 // runtime at recommendation / best runtime overall - 1
    double fifo_ratio = 0;               // FIFO runtime / best runtime at the recommended budget
    std::size_t cliff_frames = 0;        // budget just below the steepest runtime drop (thrashing)
    std::size_t cliff_to_frames = 0;     // the next budget up, where it suddenly fits
    double cliff_factor = 0;             // how much faster the next budget is
    PolicyKind fewest_faults = PolicyKind::Clock;  // policy with the fewest major faults there
    double fault_reduction = 0;          // its fault reduction vs. the fastest policy
    std::string text;
};

// Pure function so it can be unit-tested.
Advice advise(const std::vector<GridPoint>& grid, const std::string& workload, double slack = 0.10);

// Denning's working set: average number of distinct pages referenced in
// windows of `tau` consecutive references.
double working_set_size(const std::vector<std::uint32_t>& refs, std::size_t tau);

// Each bench emits JSON lines through Out (see telemetry.hpp).
void bench_grid(const PagerConfig& base, const WorkloadConfig& wc, const std::vector<std::size_t>& budgets);
void bench_latency(const PagerConfig& base);
void bench_scaling(const PagerConfig& base, const WorkloadConfig& wc, const std::vector<int>& compressors);
void bench_compression(const PagerConfig& base, const WorkloadConfig& wc);
void bench_locality(const PagerConfig& base, const WorkloadConfig& wc);
// Kernel experiment (no PageForge code): do VirtualAlloc/VirtualProtect/VirtualFree
// cycles scale when several threads call them on their own private pages?
void bench_vmscale(const std::vector<int>& thread_counts, int ops_per_thread);

}  // namespace pf
