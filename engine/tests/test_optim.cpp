// Tests for the optimizations: prefetch, batched eviction, incompressible
// hint, PFF auto-tuning, and the pf::Memory modes.
#include <cstring>
#include <random>
#include <vector>

#include "doctest.h"
#include "lib/memory.hpp"
#include "vm/pager.hpp"
#include "vm/sys.hpp"
#include "workloads/workload.hpp"

using namespace pf;

namespace {

// Writes a pattern into every page, then reads it all back `passes` times in
// order. Returns the number of mismatching words.
std::size_t write_then_scan(Pager& pager, int passes) {
    const std::size_t words = page_size() / 8, n = pager.num_pages();
    for (std::size_t p = 0; p < n; ++p) {
        auto* w = reinterpret_cast<std::uint64_t*>(pager.page_addr(p));
        for (std::size_t i = 0; i < words; i += 5) w[i] = p * 7919u + i;
    }
    std::size_t bad = 0;
    for (int pass = 0; pass < passes; ++pass)
        for (std::size_t p = 0; p < n; ++p) {
            auto* w = reinterpret_cast<const std::uint64_t*>(pager.page_addr(p));
            for (std::size_t i = 0; i < words; ++i)
                if (w[i] != ((i % 5 == 0) ? p * 7919u + i : 0)) ++bad;
        }
    return bad;
}

}  // namespace

TEST_CASE("Prefetch keeps data correct and removes most faults on an in-order scan") {
    std::uint64_t faults[2];
    for (int on = 0; on < 2; ++on) {
        CAPTURE(on);
        PagerConfig pc;
        pc.num_pages = 1024;
        pc.frames = 128;
        pc.policy = PolicyKind::FIFO;
        pc.prefetch = on == 1;
        Pager pager(pc);
        Pager::register_thread(0, pc.num_pages);
        CHECK(write_then_scan(pager, 2) == 0);
        CHECK(pager.committed() <= pc.frames);
        faults[on] = pager.stats().major_faults;
        if (on) CHECK(pager.stats().prefetched > 0);
    }
    CHECK(faults[1] * 4 < faults[0]);  // at least 4x fewer faults
}

TEST_CASE("Prefetch never touches pages the thread does not own") {
    PagerConfig pc;
    pc.num_pages = 256;
    pc.frames = 64;
    pc.prefetch = true;
    Pager pager(pc);
    Pager::register_thread(0, 100);  // owns pages [0, 100) only
    std::uint64_t sink = 0;
    for (std::size_t p = 0; p < 100; ++p) sink += *reinterpret_cast<volatile std::uint64_t*>(pager.page_addr(p));
    (void)sink;
    for (std::size_t p = 100; p < 256; ++p) CHECK(pager.state(p) == PageState::Untouched);
}

TEST_CASE("Batched eviction keeps data correct and merges system calls") {
    for (std::size_t batch : {std::size_t{1}, std::size_t{16}}) {
        CAPTURE(batch);
        PagerConfig pc;
        pc.num_pages = 1024;
        pc.frames = 128;
        pc.policy = PolicyKind::FIFO;
        pc.evict_batch = batch;
        Pager pager(pc);
        Pager::register_thread();
        sys::reset_counters();
        CHECK(write_then_scan(pager, 1) == 0);
        const auto ev = pager.stats().evictions.load();
        const auto dec = sys::counters().decommit.load();
        if (batch == 1) CHECK(dec == ev);
        else CHECK(dec * 4 < ev);  // FIFO victims on a scan are neighbours: one call per run
    }
}

TEST_CASE("Incompressible pages skip LZ4 on later evictions and stay correct") {
    PagerConfig pc;
    pc.num_pages = 256;
    pc.frames = 32;
    pc.policy = PolicyKind::FIFO;
    pc.skip_incompressible = true;
    Pager pager(pc);
    Pager::register_thread();
    std::mt19937_64 rng(1);
    std::vector<std::uint64_t> copy(pc.num_pages * page_size() / 8);
    for (std::size_t i = 0; i < copy.size(); ++i) copy[i] = rng();
    const std::size_t words = page_size() / 8;
    for (int pass = 0; pass < 3; ++pass)
        for (std::size_t p = 0; p < pc.num_pages; ++p)
            std::memcpy(pager.page_addr(p), &copy[p * words], page_size());
    std::size_t bad = 0;
    for (std::size_t p = 0; p < pc.num_pages; ++p)
        if (std::memcmp(pager.page_addr(p), &copy[p * words], page_size()) != 0) ++bad;
    CHECK(bad == 0);
    CHECK(pager.store().skipped_compress.load() > 0);
}

TEST_CASE("Auto-tune keeps the limit within bounds and gives RAM back when idle") {
    PagerConfig pc;
    pc.num_pages = 2048;
    pc.frames = 1024;
    pc.auto_tune = true;
    pc.prefetch = true;
    pc.evict_batch = 16;
    pc.tune_interval_ms = 10;
    Pager pager(pc);
    WorkloadConfig wc;
    wc.kind = WorkloadKind::HotCold;
    wc.num_pages = 2048;
    wc.accesses = 60000;
    WorkloadRunner r(pager, wc);
    r.init();
    RunResult res = r.run();
    CHECK(res.corruptions == 0);
    const std::size_t busy_limit = pager.frames();
    // Idle: fault cost ~0 -> the tuner should shrink the limit to its floor.
    const std::size_t floor = std::max<std::size_t>(kMinFrames, pc.frames / 64);
    for (int i = 0; i < 300 && pager.frames() > floor; ++i) Sleep(10);
    Sleep(50);  // let the last shrink step finish evicting
    CHECK(pager.frames() < busy_limit);
    CHECK(pager.frames() == floor);
    CHECK(pager.committed() <= pager.frames());
    CHECK(pager.stats().tune_shrinks.load() > 0);
}

TEST_CASE("All optimizations together: multithreaded paging loses no data") {
    PagerConfig pc;
    pc.num_pages = 1024;
    pc.frames = 256;
    pc.compressor_threads = 2;
    pc.prefetch = true;
    pc.evict_batch = 8;
    pc.skip_incompressible = true;
    pc.auto_tune = true;
    pc.tune_interval_ms = 10;
    Pager pager(pc);
    WorkloadConfig wc;
    wc.kind = WorkloadKind::Phase;
    wc.num_pages = 1024;
    wc.threads = 4;
    wc.accesses = 15000;
    wc.phase_pages = 64;
    wc.write_ratio = 0.8;
    WorkloadRunner r(pager, wc);
    r.init();
    CHECK(r.run().corruptions == 0);
}

TEST_CASE("pf::Memory gives identical results in Off, Fixed and Auto mode") {
    std::uint64_t sums[3];
    int i = 0;
    for (MemMode m : {MemMode::Off, MemMode::Fixed, MemMode::Auto}) {
        CAPTURE(mem_mode_name(m));
        MemoryOptions mo;
        mo.mode = m;
        mo.bytes = 8u << 20;                 // 8 MB of data
        mo.ram_cap_bytes = 1u << 20;         // Fixed: 1 MB of RAM
        mo.simulated_free_bytes = 3u << 20;  // Auto: only 3 MB of RAM free
        Memory mem(mo);
        mem.register_this_thread();
        auto* a = mem.alloc<std::uint64_t>(mo.bytes / 8);
        const std::size_t n = mo.bytes / 8;
        // Compressible data (like real tables: small numbers, repeated fields).
        for (std::size_t k = 0; k < n; ++k) a[k] = (k / 64) % 1000;
        std::mt19937 rng(5);
        for (int k = 0; k < 200000; ++k) a[rng() % n] += 3;
        std::uint64_t s = 0;
        for (std::size_t k = 0; k < n; ++k) s = s * 31 + a[k];
        sums[i++] = s;
        if (m != MemMode::Off) CHECK(mem.report().peak_ram_bytes < static_cast<double>(mo.bytes) / 2);
    }
    CHECK(sums[0] == sums[1]);
    CHECK(sums[0] == sums[2]);
}

TEST_CASE("Automatic mode stays out of the way when RAM is plentiful") {
    MemoryOptions mo;
    mo.bytes = 8u << 20;
    mo.simulated_free_bytes = 64u << 20;  // far more than the data
    Memory mem(mo);
    mem.register_this_thread();
    auto* a = mem.alloc<std::uint64_t>(mo.bytes / 8);
    for (std::size_t k = 0; k < mo.bytes / 8; ++k) a[k] = k;
    CHECK(mem.pager()->stats().major_faults.load() == 0);  // committed up front: no faults
    CHECK_FALSE(mem.compressing());
}

TEST_CASE("Automatic mode compresses when RAM is squeezed and recovers afterwards") {
    MemoryOptions mo;
    mo.bytes = 16u << 20;
    mo.simulated_free_bytes = 64u << 20;
    Memory mem(mo);
    mem.register_this_thread();
    const std::size_t n = mo.bytes / 8;
    auto* a = mem.alloc<std::uint64_t>(n);
    for (std::size_t k = 0; k < n; ++k) a[k] = (k / 64) % 1000;

    mem.set_simulated_free(6u << 20);  // another program takes the RAM
    for (int i = 0; i < 200 && mem.ram_in_use() > (7u << 20); ++i) Sleep(10);
    CHECK(mem.compressing());
    CHECK(mem.ram_in_use() <= (7u << 20));  // within the budget (+1 MB slack for a chunk in flight)
    std::mt19937 rng(3);
    for (int k = 0; k < 100000; ++k) a[rng() % n] += 1;

    mem.set_simulated_free(64u << 20);  // RAM is back
    for (int i = 0; i < 100 && mem.compressing(); ++i) Sleep(10);
    CHECK_FALSE(mem.compressing());

    // Same data as a plain-memory run of the same steps.
    std::vector<std::uint64_t> ref(n);
    for (std::size_t k = 0; k < n; ++k) ref[k] = (k / 64) % 1000;
    std::mt19937 rng2(3);
    for (int k = 0; k < 100000; ++k) ref[rng2() % n] += 1;
    std::size_t bad = 0;
    for (std::size_t k = 0; k < n; ++k) bad += a[k] != ref[k];
    CHECK(bad == 0);
}
