#include "bench/bench.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <thread>
#include <unordered_map>

#include "telemetry/telemetry.hpp"
#include "vm/sys.hpp"

namespace pf {

RunSummary run_once(const PagerConfig& pc, const WorkloadConfig& wc) {
    RunSummary s;
    Pager pager(pc);
    WorkloadRunner runner(pager, wc);
    runner.init();
    pager.stats().latency.reset();
    s.r = runner.run();
    auto& st = pager.store();
    s.stored_bytes = st.stored_bytes;
    s.stored_pages = st.stored_pages;
    s.zero_pages = st.zero_pages;
    s.p50_us = pager.stats().latency.percentile(0.5);
    s.p99_us = pager.stats().latency.percentile(0.99);
    if (st.compress_calls) s.compress_us_avg = static_cast<double>(st.compress_ns) / 1000.0 / static_cast<double>(st.compress_calls);
    if (st.decompress_calls) s.decompress_us_avg = static_cast<double>(st.decompress_ns) / 1000.0 / static_cast<double>(st.decompress_calls);
    return s;
}

double working_set_size(const std::vector<std::uint32_t>& refs, std::size_t tau) {
    if (refs.empty() || tau == 0) return 0;
    std::unordered_map<std::uint32_t, std::size_t> count;
    double sum = 0;
    std::size_t windows = 0;
    for (std::size_t i = 0; i < refs.size(); ++i) {
        ++count[refs[i]];
        if (i >= tau) {
            auto it = count.find(refs[i - tau]);
            if (--it->second == 0) count.erase(it);
        }
        if (i + 1 >= tau) {
            sum += static_cast<double>(count.size());
            ++windows;
        }
    }
    return windows ? sum / static_cast<double>(windows) : static_cast<double>(count.size());
}

static const char* display_name(PolicyKind k) {
    switch (k) {
        case PolicyKind::FIFO: return "FIFO";
        case PolicyKind::Clock: return "Clock";
        default: return "Random";
    }
}

Advice advise(const std::vector<GridPoint>& grid, const std::string& workload, double slack) {
    Advice a;
    if (grid.empty()) return a;
    // Best (fastest) policy per budget.
    std::map<std::size_t, GridPoint> best_at;
    std::map<std::size_t, double> fifo_at;
    for (const auto& g : grid) {
        auto it = best_at.find(g.frames);
        if (it == best_at.end() || g.run_ms < it->second.run_ms) best_at[g.frames] = g;
        if (g.policy == PolicyKind::FIFO) fifo_at[g.frames] = g.run_ms;
    }
    double best_ms = 1e300, worst_ms = 0;
    for (auto& [f, g] : best_at) {
        best_ms = std::min(best_ms, g.run_ms);
        worst_ms = std::max(worst_ms, g.run_ms);
    }
    a.max_frames = best_at.rbegin()->first;
    // Knee rule: the smallest budget that already captures (1 - slack) of the
    // total possible speed-up between the smallest and the largest budget.
    const double threshold = best_ms + slack * (worst_ms - best_ms);
    for (auto& [f, g] : best_at) {
        if (g.run_ms <= threshold) {
            a.recommended_frames = f;
            a.best = g.policy;
            a.slowdown = g.run_ms / best_ms - 1.0;
            auto fi = fifo_at.find(f);
            a.fifo_ratio = fi != fifo_at.end() ? fi->second / g.run_ms : 0;
            break;
        }
    }
    // Thrashing cliff: the steepest drop in runtime between two neighbouring
    // budgets. Just below it, the working set no longer fits in RAM.
    {
        const GridPoint* prev = nullptr;
        for (auto& [f, g] : best_at) {
            if (prev && g.run_ms > 0) {
                const double factor = prev->run_ms / g.run_ms;
                if (factor > a.cliff_factor) {
                    a.cliff_factor = factor;
                    a.cliff_frames = prev->frames;
                    a.cliff_to_frames = f;
                }
            }
            prev = &g;
        }
        if (a.cliff_factor < 1.5) a.cliff_frames = a.cliff_to_frames = 0;  // no real cliff
    }
    a.ram_saving = a.max_frames ? 1.0 - static_cast<double>(a.recommended_frames) / static_cast<double>(a.max_frames) : 0;
    a.ok = a.recommended_frames > 0;

    char buf[768];
    const double mb = static_cast<double>(a.recommended_frames * page_size()) / (1024.0 * 1024.0);
    int n = std::snprintf(buf, sizeof buf,
                          "For the '%s' workload, use %s with at least %zu frames (%.1f MB). That captures 90%% of the possible "
                          "speed-up with %.0f%% less RAM than the largest budget tested (%.0f ms vs. %.0f ms).",
                          workload.c_str(), display_name(a.best), a.recommended_frames, mb, a.ram_saving * 100.0,
                          best_ms * (1.0 + a.slowdown), best_ms);
    std::string text(buf, static_cast<std::size_t>(std::max(0, n)));
    if (a.fifo_ratio > 1.05 && a.best != PolicyKind::FIFO) {
        std::snprintf(buf, sizeof buf, " FIFO would be %.1fx slower at that budget.", a.fifo_ratio);
        text += buf;
    }
    // Fewest page faults at the recommended budget (may differ from fastest).
    {
        const GridPoint* fewest = nullptr;
        const GridPoint* chosen = nullptr;
        for (const auto& g : grid) {
            if (g.frames != a.recommended_frames) continue;
            if (!fewest || g.faults < fewest->faults) fewest = &g;
            if (g.policy == a.best) chosen = &g;
        }
        if (fewest && chosen && fewest->policy != a.best && chosen->faults > 0) {
            a.fewest_faults = fewest->policy;
            a.fault_reduction = 1.0 - static_cast<double>(fewest->faults) / static_cast<double>(chosen->faults);
            if (a.fault_reduction > 0.03) {
                std::snprintf(buf, sizeof buf,
                              " Note: %s causes %.0f%% fewer page faults, but emulating its reference bit in software "
                              "costs extra minor faults; with a disk-backed swap (milliseconds per fault) %s would win.",
                              display_name(fewest->policy), a.fault_reduction * 100.0, display_name(fewest->policy));
                text += buf;
            }
        }
    }
    if (a.cliff_frames) {
        std::snprintf(buf, sizeof buf,
                      " Thrashing cliff: going from %zu to %zu frames makes it %.1fx faster - below that, the working "
                      "set no longer fits in RAM.",
                      a.cliff_frames, a.cliff_to_frames, a.cliff_factor);
        text += buf;
    }
    a.text = text;
    return a;
}

// ------------------------------------------------------------ benches

namespace {

std::string row(const char* type, const RunSummary& s, Json extra) {
    extra.str("type", type);
    extra.num("run_ms", s.r.run_ms).integer("faults", s.r.major_faults).integer("minor", s.r.minor_faults);
    extra.integer("evictions", s.r.evictions).integer("direct", s.r.direct_reclaims).integer("async", s.r.async_evictions);
    extra.integer("accesses", s.r.accesses).integer("corruptions", s.r.corruptions);
    extra.num("p50_us", s.p50_us).num("p99_us", s.p99_us);
    extra.integer("stored_bytes", s.stored_bytes).integer("stored_pages", s.stored_pages).integer("zero_pages", s.zero_pages);
    return extra.done();
}

void progress(const std::string& what, int i, int n) {
    Out::get().line(Json().str("type", "progress").str("what", what).sint("i", i).sint("n", n).done());
}

}  // namespace

void bench_grid(const PagerConfig& base, const WorkloadConfig& wc, const std::vector<std::size_t>& budgets) {
    const PolicyKind policies[] = {PolicyKind::FIFO, PolicyKind::Clock, PolicyKind::Random};
    const auto trace = workload_trace(wc);
    std::vector<GridPoint> grid;
    const int total = static_cast<int>(budgets.size() * 3);
    int i = 0;
    for (std::size_t frames : budgets) {
        for (PolicyKind pk : policies) {
            progress("grid", i++, total);
            PagerConfig pc = base;
            pc.frames = frames;
            pc.policy = pk;
            RunSummary s = run_once(pc, wc);
            grid.push_back({pk, frames, s.r.run_ms, s.r.major_faults});
            Out::get().line(row("grid_row", s, Json().str("policy", policy_name(pk)).integer("frames", frames)));
        }
        // OPT (offline lower bound) on the same access trace.
        SimResult opt = simulate_opt(trace, frames);
        Out::get().line(Json().str("type", "opt_row").integer("frames", frames).integer("faults", opt.faults).done());
    }
    const std::size_t tau = std::max<std::size_t>(1000, std::min<std::size_t>(20000, trace.size() / 10));
    const double ws = working_set_size(trace, tau);
    Advice a = advise(grid, workload_name(wc.kind));
    Json j;
    j.str("type", "advisor").boolean("ok", a.ok).str("workload", workload_name(wc.kind));
    j.str("best_policy", policy_name(a.best)).integer("recommended_frames", a.recommended_frames);
    j.integer("max_frames", a.max_frames).num("ram_saving", a.ram_saving).num("slowdown", a.slowdown);
    j.num("fifo_ratio", a.fifo_ratio).integer("cliff_frames", a.cliff_frames).integer("cliff_to_frames", a.cliff_to_frames).num("cliff_factor", a.cliff_factor);
    j.str("fewest_faults_policy", policy_name(a.fewest_faults)).num("fault_reduction", a.fault_reduction);
    j.num("working_set", ws).integer("ws_tau", tau).str("text", a.text);
    Out::get().line(j.done());
}

void bench_latency(const PagerConfig& base) {
    // Every page is initialised (so it ends up compressed), then we sweep the
    // region sequentially with a tiny budget: each access is a major fault.
    PagerConfig pc = base;
    pc.num_pages = 2048;
    pc.frames = 64;
    pc.policy = PolicyKind::FIFO;
    pc.compressor_threads = 0;
    WorkloadConfig wc;
    wc.kind = WorkloadKind::Seq;
    wc.num_pages = pc.num_pages;
    Pager pager(pc);
    WorkloadRunner runner(pager, wc);
    runner.init();
    Pager::register_thread();
    pager.stats().latency.reset();
    sys::reset_counters();

    std::vector<double> rt;
    rt.reserve(pc.num_pages);
    std::uint64_t sink = 0;
    const std::uint64_t maj0 = pager.stats().major_faults;
    for (std::size_t p = 0; p < pc.num_pages; ++p) {
        volatile std::uint64_t* q = reinterpret_cast<volatile std::uint64_t*>(pager.page_addr(p)) + 1;
        const std::int64_t t0 = qpc_now();
        sink += *q;
        rt.push_back(qpc_to_us(qpc_now() - t0));
    }
    const std::uint64_t faults = pager.stats().major_faults - maj0;
    // Baseline: the same load on a page that is already resident.
    std::vector<double> base_rt;
    volatile std::uint64_t* hot = reinterpret_cast<volatile std::uint64_t*>(pager.page_addr(pc.num_pages - 1)) + 1;
    for (int k = 0; k < 2000; ++k) {
        const std::int64_t t0 = qpc_now();
        sink += *hot;
        base_rt.push_back(qpc_to_us(qpc_now() - t0));
    }
    (void)sink;
    auto pct = [](std::vector<double> v, double p) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))];
    };
    double mean = 0;
    for (double x : rt) mean += x;
    mean /= static_cast<double>(rt.size());
    auto& st = pager.store();
    auto& sc = sys::counters();
    Json j;
    j.str("type", "latency").integer("samples", rt.size()).integer("faults", faults);
    j.num("rt_p50_us", pct(rt, 0.5)).num("rt_p99_us", pct(rt, 0.99)).num("rt_mean_us", mean);
    j.num("handler_p50_us", pager.stats().latency.percentile(0.5)).num("handler_p99_us", pager.stats().latency.percentile(0.99));
    j.num("resident_access_us", pct(base_rt, 0.5));
    j.num("compress_us", st.compress_calls ? static_cast<double>(st.compress_ns) / 1000.0 / static_cast<double>(st.compress_calls) : 0);
    j.num("decompress_us", st.decompress_calls ? static_cast<double>(st.decompress_ns) / 1000.0 / static_cast<double>(st.decompress_calls) : 0);
    j.num("syscalls_per_fault", faults ? static_cast<double>(sc.commit + sc.decommit + sc.protect) / static_cast<double>(faults) : 0);
    Out::get().line(j.done());
}

void bench_scaling(const PagerConfig& base, const WorkloadConfig& wc, const std::vector<int>& compressors) {
    int i = 0;
    for (int k : compressors) {
        progress("scaling", i++, static_cast<int>(compressors.size()));
        PagerConfig pc = base;
        pc.compressor_threads = k;
        RunSummary s = run_once(pc, wc);
        const double evict_per_s = s.r.run_ms > 0 ? static_cast<double>(s.r.evictions) * 1000.0 / s.r.run_ms : 0;
        Out::get().line(row("scaling_row", s, Json().sint("compressors", k).num("evict_per_s", evict_per_s)));
    }
}

void bench_compression(const PagerConfig& base, const WorkloadConfig& wc) {
    for (bool on : {true, false}) {
        PagerConfig pc = base;
        pc.compress = on;
        RunSummary s = run_once(pc, wc);
        Out::get().line(row("compression_row", s, Json().boolean("compress", on).num("compress_us", s.compress_us_avg).num("decompress_us", s.decompress_us_avg)));
    }
}

void bench_locality(const PagerConfig& base, const WorkloadConfig& wc) {
    for (WorkloadKind k : {WorkloadKind::RowMajor, WorkloadKind::ColMajor}) {
        WorkloadConfig w = wc;
        w.kind = k;
        RunSummary s = run_once(base, w);
        Out::get().line(row("locality_row", s, Json().str("order", k == WorkloadKind::RowMajor ? "row" : "column")));
    }
}

void bench_vmscale(const std::vector<int>& thread_counts, int ops_per_thread) {
    double single = 0;
    for (int threads : thread_counts) {
        progress("vmscale", 0, 1);
        std::vector<std::thread> ts;
        const std::int64_t t0 = qpc_now();
        for (int t = 0; t < threads; ++t)
            ts.emplace_back([ops_per_thread] {
                const std::size_t ps = page_size();
                auto* p = static_cast<char*>(VirtualAlloc(nullptr, ps * 64, MEM_RESERVE, PAGE_NOACCESS));
                for (int i = 0; i < ops_per_thread; ++i) {
                    char* pg = p + ps * static_cast<std::size_t>(i % 64);
                    VirtualAlloc(pg, ps, MEM_COMMIT, PAGE_READWRITE);  // like a fault-in
                    pg[0] = 1;
                    DWORD old;
                    VirtualProtect(pg, ps, PAGE_READONLY, &old);       // like eviction step 1
                    VirtualFree(pg, ps, MEM_DECOMMIT);                 // like eviction step 3
                }
                VirtualFree(p, 0, MEM_RELEASE);
            });
        for (auto& t : ts) t.join();
        const double s = qpc_to_ms(qpc_now() - t0) / 1000.0;
        const double total = static_cast<double>(threads) * ops_per_thread;
        const double tput = total / s;
        if (threads == thread_counts.front()) single = tput;
        Out::get().line(Json().str("type", "vmscale_row").sint("threads", threads).num("seconds", s)
                            .num("cycles_per_s", tput).num("us_per_cycle_per_thread", s * 1e6 / ops_per_thread)
                            .num("speedup", single > 0 ? tput / single : 0).done());
    }
}

}  // namespace pf
