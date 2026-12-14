// PageForge command-line entry point.
//
//   pageforge run       --workload hotcold --pages 4096 --frames 512 --policy clock
//                       [--threads 1] [--compressors 0] [--accesses 200000]
//                       [--sabotage 0|1] [--race-us 0] [--compress 1] [--interval 50]
//                       [--record file.jsonl]
//   pageforge belady    --frames 3            (Belady's anomaly on real faults)
//   pageforge trace     --workload ... --frames N   (offline FIFO/Clock/Random/OPT)
//   pageforge bench     grid|latency|scaling|compression|locality [options]
//   pageforge selftest-livelock
//
// All output is newline-delimited JSON on stdout.
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "bench/bench.hpp"
#include "telemetry/telemetry.hpp"
#include "vm/pager.hpp"
#include "vm/sys.hpp"
#include "workloads/workload.hpp"

using namespace pf;

namespace {

struct Args {
    std::string cmd, sub;
    std::map<std::string, std::string> kv;

    std::string get(const std::string& k, const std::string& def) const {
        auto it = kv.find(k);
        return it == kv.end() ? def : it->second;
    }
    long long num(const std::string& k, long long def) const {
        auto it = kv.find(k);
        return it == kv.end() ? def : std::atoll(it->second.c_str());
    }
    double real(const std::string& k, double def) const {
        auto it = kv.find(k);
        return it == kv.end() ? def : std::atof(it->second.c_str());
    }
};

Args parse(int argc, char** argv) {
    Args a;
    int i = 1;
    if (i < argc) a.cmd = argv[i++];
    if (i < argc && argv[i][0] != '-') a.sub = argv[i++];
    for (; i < argc; ++i) {
        std::string k = argv[i];
        if (k.rfind("--", 0) != 0) continue;
        k = k.substr(2);
        std::string v = "1";
        if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) v = argv[++i];
        a.kv[k] = v;
    }
    return a;
}

[[noreturn]] void die(const std::string& msg) {
    Out::get().line(Json().str("type", "error").str("message", msg).done());
    std::fprintf(stderr, "pageforge: %s\n", msg.c_str());
    std::exit(2);
}

PagerConfig pager_cfg(const Args& a) {
    PagerConfig c;
    c.num_pages = static_cast<std::size_t>(a.num("pages", 4096));
    c.frames = static_cast<std::size_t>(a.num("frames", 512));
    if (!parse_policy(a.get("policy", "clock"), c.policy)) die("unknown policy (fifo|clock|random)");
    c.compress = a.num("compress", 1) != 0;
    c.sabotage = a.num("sabotage", 0) != 0;
    c.race_window_us = static_cast<unsigned>(a.num("race-us", 0));
    c.compressor_threads = static_cast<int>(a.num("compressors", 0));
    c.seed = static_cast<std::uint32_t>(a.num("seed", 42));
    return c;
}

WorkloadConfig workload_cfg(const Args& a, std::size_t pages) {
    WorkloadConfig w;
    if (!parse_workload(a.get("workload", "hotcold"), w.kind))
        die("unknown workload (seq|random|hotcold|phase|belady|rowmajor|colmajor)");
    w.num_pages = pages;
    w.accesses = static_cast<std::uint64_t>(a.num("accesses", 200000));
    w.threads = static_cast<int>(a.num("threads", 1));
    w.write_ratio = a.real("write-ratio", 0.3);
    w.seed = static_cast<std::uint32_t>(a.num("wseed", 7));
    w.phase_pages = static_cast<std::size_t>(a.num("phase-pages", 768));
    w.phase_length = static_cast<std::uint64_t>(a.num("phase-length", 20000));
    w.locality_cols = static_cast<std::size_t>(a.num("cols", 64));
    return w;
}

std::string config_json(const PagerConfig& p, const WorkloadConfig& w) {
    Json j;
    j.str("type", "start").str("workload", workload_name(w.kind)).str("policy", policy_name(p.policy));
    j.integer("pages", p.num_pages).integer("frames", p.frames).sint("threads", w.threads);
    j.sint("compressors", p.compressor_threads).boolean("compress", p.compress).boolean("sabotage", p.sabotage);
    j.integer("race_us", p.race_window_us).integer("accesses", w.accesses).integer("page_size", page_size());
    return j.done();
}

std::string result_json(const RunResult& r, Pager& pager) {
    auto& st = pager.store();
    Json j;
    j.str("type", "result").num("init_ms", r.init_ms).num("run_ms", r.run_ms).integer("accesses", r.accesses);
    j.integer("faults", r.major_faults).integer("minor", r.minor_faults).integer("evictions", r.evictions);
    j.integer("direct", r.direct_reclaims).integer("async", r.async_evictions).integer("waits", r.evict_waits);
    j.integer("corruptions", r.corruptions);
    j.num("p50_us", pager.stats().latency.percentile(0.5)).num("p99_us", pager.stats().latency.percentile(0.99));
    j.integer("stored_bytes", st.stored_bytes).integer("stored_pages", st.stored_pages).integer("zero_pages", st.zero_pages);
    return j.done();
}

int cmd_run(const Args& a) {
    PagerConfig pc = pager_cfg(a);
    WorkloadConfig wc = workload_cfg(a, pc.num_pages);
    if (wc.kind == WorkloadKind::Belady) die("use 'pageforge belady' for the Belady demo");
    Out::get().line(config_json(pc, wc));
    Pager pager(pc);
    WorkloadRunner runner(pager, wc);
    RunResult r;
    {
        Emitter em(pager, &runner, static_cast<int>(a.num("interval", 50)));
        runner.init();
        pager.stats().latency.reset();
        r = runner.run();
        // Let the dashboard see the final state for a moment.
        Sleep(static_cast<DWORD>(a.num("linger", 100)));
    }
    Out::get().line(result_json(r, pager));
    return 0;
}

int cmd_belady(const Args& a) {
    PagerConfig pc;
    pc.num_pages = 8;
    pc.frames = static_cast<std::size_t>(a.num("frames", 3));
    pc.policy = PolicyKind::FIFO;
    pc.allow_tiny_budget = true;
    if (!parse_policy(a.get("policy", "fifo"), pc.policy)) die("unknown policy");
    WorkloadConfig wc;
    wc.kind = WorkloadKind::Belady;
    wc.num_pages = 5;
    const auto trace = workload_trace(wc);
    const bool steps = a.num("steps", 1) != 0;

    Pager pager(pc);
    WorkloadRunner runner(pager, wc);
    runner.on_access = [&](std::uint64_t i, const Access& acc, bool faulted) {
        if (!steps) return;
        std::vector<std::int64_t> frames;
        std::int64_t hand;
        pager.snapshot_frames(frames, hand);
        std::string fr = "[";
        for (std::size_t k = 0; k < frames.size(); ++k) {
            if (k) fr += ',';
            fr += std::to_string(frames[k] < 0 ? -1 : frames[k] + 1);  // show pages as 1..5
        }
        Out::get().line(Json().str("type", "step").integer("i", i).integer("page", acc.page + 1)
                            .boolean("fault", faulted).raw("frames", fr + "]").done());
    };
    RunResult r = runner.run();
    const SimResult sim = simulate(pc.policy, trace, pc.frames);
    const SimResult opt = simulate_opt(trace, pc.frames);
    Out::get().line(Json().str("type", "belady").str("policy", policy_name(pc.policy)).integer("frames", pc.frames)
                        .integer("faults", r.major_faults).integer("sim_faults", sim.faults)
                        .integer("opt_faults", opt.faults).integer("refs", trace.size()).done());
    return 0;
}

int cmd_trace(const Args& a) {
    WorkloadConfig wc = workload_cfg(a, static_cast<std::size_t>(a.num("pages", 4096)));
    const std::size_t frames = static_cast<std::size_t>(a.num("frames", 512));
    const auto refs = workload_trace(wc);
    Json j;
    j.str("type", "trace").str("workload", workload_name(wc.kind)).integer("refs", refs.size()).integer("frames", frames);
    j.integer("fifo", simulate(PolicyKind::FIFO, refs, frames).faults);
    j.integer("clock", simulate(PolicyKind::Clock, refs, frames).faults);
    j.integer("random", simulate(PolicyKind::Random, refs, frames).faults);
    j.integer("opt", simulate_opt(refs, frames).faults);
    Out::get().line(j.done());
    return 0;
}

std::vector<std::size_t> parse_list(const std::string& s) {
    std::vector<std::size_t> v;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ','))
        if (!item.empty()) v.push_back(static_cast<std::size_t>(std::atoll(item.c_str())));
    return v;
}

int cmd_bench(const Args& a) {
    PagerConfig pc = pager_cfg(a);
    WorkloadConfig wc = workload_cfg(a, pc.num_pages);
    Out::get().line(Json().str("type", "bench_start").str("bench", a.sub).done());
    if (a.sub == "grid") {
        const std::size_t n = pc.num_pages;
        std::vector<std::size_t> budgets = parse_list(a.get("budgets", ""));
        if (budgets.empty()) budgets = {n / 16, n / 8, n / 4, n * 3 / 8, n / 2, n * 5 / 8, n * 3 / 4};
        bench_grid(pc, wc, budgets);
    } else if (a.sub == "latency") {
        bench_latency(pc);
    } else if (a.sub == "scaling") {
        std::vector<int> ks;
        for (auto k : parse_list(a.get("list", "0,1,2,4,8"))) ks.push_back(static_cast<int>(k));
        if (a.kv.find("threads") == a.kv.end()) wc.threads = 4;
        bench_scaling(pc, wc, ks);
    } else if (a.sub == "compression") {
        bench_compression(pc, wc);
    } else if (a.sub == "locality") {
        if (a.kv.find("pages") == a.kv.end()) pc.num_pages = wc.num_pages = 1024;
        if (a.kv.find("frames") == a.kv.end()) pc.frames = 128;
        bench_locality(pc, wc);
    } else if (a.sub == "vmscale") {
        std::vector<int> ks;
        for (auto k : parse_list(a.get("list", "1,2,4,8"))) ks.push_back(static_cast<int>(k));
        bench_vmscale(ks, static_cast<int>(a.num("ops", 30000)));
    } else {
        die("unknown bench (grid|latency|scaling|compression|locality|vmscale)");
    }
    Out::get().line(Json().str("type", "bench_done").str("bench", a.sub).done());
    return 0;
}

int cmd_selftest_livelock() {
    // Two pages, ONE frame, and an 8-byte load that straddles both pages: the
    // instruction can never complete, so the guard must stop it.
    PagerConfig pc;
    pc.num_pages = 2;
    pc.frames = 1;
    pc.allow_tiny_budget = true;
    pc.policy = PolicyKind::FIFO;
    Pager pager(pc);
    Pager::register_thread();
    volatile std::uint64_t* p = reinterpret_cast<volatile std::uint64_t*>(pager.base() + page_size() - 4);
    std::uint64_t v = *p;  // never returns
    std::printf("unexpected: load completed (%llu)\n", static_cast<unsigned long long>(v));
    return 1;
}

void usage() {
    std::fprintf(stderr,
                 "PageForge - a virtual memory lab on real Windows page faults\n"
                 "usage: pageforge run|belady|trace|bench <grid|latency|scaling|compression|locality> [--options]\n");
}

}  // namespace

int productdb_main(int argc, char** argv);  // examples/productdb.cpp

int main(int argc, char** argv) {
    // "pageforge db ..." runs the productdb example (so the dashboard can start it).
    if (argc >= 2 && std::string(argv[1]) == "db") return productdb_main(argc - 1, argv + 1);
    Args a = parse(argc, argv);
    if (a.kv.count("record")) Out::get().open_record(a.get("record", ""));
    try {
        if (a.cmd == "run") return cmd_run(a);
        if (a.cmd == "belady") return cmd_belady(a);
        if (a.cmd == "trace") return cmd_trace(a);
        if (a.cmd == "bench") return cmd_bench(a);
        if (a.cmd == "selftest-livelock") return cmd_selftest_livelock();
    } catch (const std::exception& e) {
        die(e.what());
    }
    usage();
    return a.cmd.empty() ? 0 : 2;
}
