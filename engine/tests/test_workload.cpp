#include "doctest.h"
#include "vm/pager.hpp"
#include "workloads/workload.hpp"

using namespace pf;

namespace {
RunResult run_mt(bool sabotage, unsigned race_us, int compressors, int threads, std::uint64_t accesses) {
    PagerConfig pc;
    pc.num_pages = 1024;
    pc.frames = 128;
    pc.policy = PolicyKind::Clock;
    pc.compressor_threads = compressors;
    pc.sabotage = sabotage;
    pc.race_window_us = race_us;
    Pager pager(pc);
    WorkloadConfig wc;
    wc.kind = WorkloadKind::Random;
    wc.num_pages = 1024;
    wc.threads = threads;
    wc.accesses = accesses;
    wc.write_ratio = 0.8;
    WorkloadRunner r(pager, wc);
    r.init();
    return r.run();
}
}  // namespace

TEST_CASE("Multithreaded paging with a compressor pool loses no data (safe mode)") {
    for (int k : {1, 4}) {
        CAPTURE(k);
        RunResult res = run_mt(false, 0, k, 4, 15000);
        CHECK(res.corruptions == 0);
        CHECK(res.async_evictions > 0);
    }
}

TEST_CASE("Safe mode stays at zero corruption even with a wide race window") {
    // race_us only applies in sabotage mode; safe mode must never lose writes.
    RunResult res = run_mt(false, 200, 4, 4, 15000);
    CHECK(res.corruptions == 0);
}

TEST_CASE("Sabotage mode loses writes and the workload detects it") {
    RunResult res = run_mt(true, 200, 4, 4, 15000);
    CHECK(res.corruptions > 0);
}

TEST_CASE("Locality: column-major order causes many more faults than row-major") {
    auto faults = [](WorkloadKind k) {
        PagerConfig pc;
        pc.num_pages = 256;
        pc.frames = 32;
        Pager pager(pc);
        WorkloadConfig wc;
        wc.kind = k;
        wc.num_pages = 256;
        wc.locality_cols = 32;
        WorkloadRunner r(pager, wc);
        r.init();
        return r.run().major_faults;
    };
    auto row = faults(WorkloadKind::RowMajor);
    auto col = faults(WorkloadKind::ColMajor);
    CHECK(col > row * 10);
}

TEST_CASE("Workload trace is deterministic") {
    WorkloadConfig wc;
    wc.kind = WorkloadKind::HotCold;
    wc.num_pages = 100;
    wc.accesses = 500;
    CHECK(workload_trace(wc) == workload_trace(wc));
    CHECK(workload_trace(wc).size() == 500);
}
