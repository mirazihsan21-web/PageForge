#include <cstring>
#include <thread>
#include <vector>

#include "doctest.h"
#include "telemetry/telemetry.hpp"
#include "vm/pager.hpp"
#include "vm/sys.hpp"
#include "workloads/workload.hpp"

using namespace pf;

TEST_CASE("Belady's anomaly happens on REAL page faults") {
    for (auto [frames, expected] : {std::pair<std::size_t, std::uint64_t>{3, 9}, {4, 10}}) {
        PagerConfig pc;
        pc.num_pages = 8;
        pc.frames = frames;
        pc.policy = PolicyKind::FIFO;
        pc.allow_tiny_budget = true;
        Pager pager(pc);
        WorkloadConfig wc;
        wc.kind = WorkloadKind::Belady;
        wc.num_pages = 5;
        WorkloadRunner r(pager, wc);
        RunResult res = r.run();
        CHECK(res.major_faults == expected);
        CHECK(res.corruptions == 0);
    }
}

TEST_CASE("Pager refuses budgets below the minimum frame count") {
    PagerConfig pc;
    pc.num_pages = 64;
    pc.frames = 4;
    CHECK_THROWS(Pager(pc));
}

TEST_CASE("Data survives heavy paging: region 8x larger than RAM, every policy") {
    for (PolicyKind k : {PolicyKind::FIFO, PolicyKind::Clock, PolicyKind::Random}) {
        CAPTURE(policy_name(k));
        PagerConfig pc;
        pc.num_pages = 512;
        pc.frames = 64;
        pc.policy = k;
        Pager pager(pc);
        Pager::register_thread();
        const std::size_t words = page_size() / 8;
        // Write a unique pattern into every page (forces many evictions).
        for (std::size_t p = 0; p < pc.num_pages; ++p) {
            auto* w = reinterpret_cast<std::uint64_t*>(pager.page_addr(p));
            for (std::size_t i = 0; i < words; i += 7) w[i] = p * 1000003ull + i;
        }
        CHECK(pager.committed() <= pc.frames);
        CHECK(pager.stats().evictions > 0);
        // Read it all back, twice, in different orders.
        std::size_t bad = 0;
        for (int pass = 0; pass < 2; ++pass)
            for (std::size_t q = 0; q < pc.num_pages; ++q) {
                std::size_t p = pass == 0 ? q : (q * 37) % pc.num_pages;
                auto* w = reinterpret_cast<std::uint64_t*>(pager.page_addr(p));
                for (std::size_t i = 0; i < words; ++i) {
                    std::uint64_t want = (i % 7 == 0) ? p * 1000003ull + i : 0;
                    if (w[i] != want) ++bad;
                }
            }
        CHECK(bad == 0);
        CHECK(pager.committed() <= pc.frames);
    }
}

TEST_CASE("Clock uses software reference bits (minor faults)") {
    PagerConfig pc;
    pc.num_pages = 256;
    pc.frames = 32;
    pc.policy = PolicyKind::Clock;
    Pager pager(pc);
    WorkloadConfig wc;
    wc.kind = WorkloadKind::HotCold;
    wc.num_pages = 256;
    wc.accesses = 20000;
    WorkloadRunner r(pager, wc);
    r.init();
    RunResult res = r.run();
    CHECK(res.minor_faults > 0);
    CHECK(res.corruptions == 0);
}

TEST_CASE("Zero pages are stored as nothing and compression shrinks data") {
    PagerConfig pc;
    pc.num_pages = 512;
    pc.frames = 32;
    Pager pager(pc);
    WorkloadConfig wc;
    wc.kind = WorkloadKind::Seq;
    wc.num_pages = 512;
    wc.accesses = 1;
    WorkloadRunner r(pager, wc);
    r.init();
    auto& st = pager.store();
    CHECK(st.stored_pages.load() > 0);
    CHECK(st.stored_bytes.load() < st.stored_pages.load() * page_size() / 2);  // > 2x compression
    // Read every page once: untouched "zero" pages get faulted in and evicted
    // as zero pages.
    Pager::register_thread();
    std::uint64_t sink = 0;
    for (std::size_t p = 0; p < 512; ++p) sink += *reinterpret_cast<volatile std::uint64_t*>(pager.page_addr(p));
    (void)sink;
    CHECK(st.zero_pages.load() > 0);
}

TEST_CASE("Budget is real: committed pages never exceed frames, OS private bytes stay bounded") {
    PagerConfig pc;
    pc.num_pages = 4096;  // 16 MB of address space
    pc.frames = 256;      // 1 MB of RAM budget
    Pager pager(pc);
    WorkloadConfig wc;
    wc.kind = WorkloadKind::Random;
    wc.num_pages = 4096;
    wc.accesses = 30000;
    WorkloadRunner r(pager, wc);
    const std::uint64_t before = proc_stats().private_bytes;
    r.init();
    r.run();
    const std::uint64_t after = proc_stats().private_bytes;
    CHECK(pager.committed() <= pc.frames);
    // The workload touched 16 MB; private memory may grow by the 1 MB budget
    // plus the compressed store, but nowhere near 16 MB.
    const double grew_mb = (static_cast<double>(after) - static_cast<double>(before)) / (1024.0 * 1024.0);
    CHECK(grew_mb < 10.0);
}
