#include "telemetry/telemetry.hpp"

#include <psapi.h>

#include <cmath>
#include <cstdio>

#include "vm/sys.hpp"

namespace pf {

// ------------------------------------------------------------ output

Out& Out::get() {
    static Out o;
    return o;
}

void Out::open_record(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    if (rec_) std::fclose(rec_);
    rec_ = std::fopen(path.c_str(), "wb");
}

void Out::line(const std::string& json) {
    std::lock_guard<std::mutex> g(mu_);
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    if (rec_) {
        std::fwrite(json.data(), 1, json.size(), rec_);
        std::fputc('\n', rec_);
    }
}

Out::~Out() {
    if (rec_) std::fclose(rec_);
}

// ------------------------------------------------------------ json

void Json::key(const char* k) {
    if (!s_.empty()) s_ += ',';
    s_ += '"';
    s_ += k;
    s_ += "\":";
}

std::string Json::escape(const std::string& v) {
    std::string o = "\"";
    for (char c : v) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof b, "\\u%04x", c);
                    o += b;
                } else {
                    o += c;
                }
        }
    }
    return o + "\"";
}

Json& Json::num(const char* k, double v) {
    key(k);
    if (!std::isfinite(v)) v = 0;
    char b[64];
    std::snprintf(b, sizeof b, "%.4g", v);
    s_ += b;
    return *this;
}
Json& Json::integer(const char* k, std::uint64_t v) {
    key(k);
    s_ += std::to_string(v);
    return *this;
}
Json& Json::sint(const char* k, std::int64_t v) {
    key(k);
    s_ += std::to_string(v);
    return *this;
}
Json& Json::str(const char* k, const std::string& v) {
    key(k);
    s_ += escape(v);
    return *this;
}
Json& Json::boolean(const char* k, bool v) {
    key(k);
    s_ += v ? "true" : "false";
    return *this;
}
Json& Json::raw(const char* k, const std::string& json) {
    key(k);
    s_ += json;
    return *this;
}

// ------------------------------------------------------------ OS stats

ProcStats proc_stats() {
    ProcStats s;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.private_bytes = pmc.PrivateUsage;
        s.working_set = pmc.WorkingSetSize;
        s.os_page_faults = pmc.PageFaultCount;
    }
    return s;
}

// ------------------------------------------------------------ tick

std::string tick_json(Pager& pager, WorkloadRunner* runner, double t_ms) {
    const std::size_t n = pager.num_pages();
    std::string states(n, '.');
    for (std::size_t i = 0; i < n; ++i) states[i] = state_char(pager.state(i));

    std::vector<std::int64_t> frames;
    std::int64_t hand = -1;
    pager.snapshot_frames(frames, hand);
    std::int64_t hand_page = -1;
    if (hand >= 0 && static_cast<std::size_t>(hand) < frames.size()) hand_page = frames[static_cast<std::size_t>(hand)];

    auto& st = pager.stats();
    auto& store = pager.store();
    auto& sc = sys::counters();
    const ProcStats ps = proc_stats();
    const std::uint64_t stored_pages = store.stored_pages.load();
    const std::uint64_t stored_bytes = store.stored_bytes.load();

    Json j;
    j.str("type", "tick").num("t", t_ms).str("states", states).sint("hand_page", hand_page);
    j.integer("frames", pager.frames()).integer("committed", pager.committed());
    j.integer("major", st.major_faults).integer("minor", st.minor_faults).integer("writes", st.write_faults);
    j.integer("evictions", st.evictions).integer("direct", st.direct_reclaims).integer("async", st.async_evictions);
    j.integer("waits", st.evict_waits);
    j.num("p50_us", st.latency.percentile(0.50)).num("p99_us", st.latency.percentile(0.99));
    j.integer("stored_pages", stored_pages).integer("zero_pages", store.zero_pages.load()).integer("stored_bytes", stored_bytes);
    // How big the stored pages would be uncompressed vs. how big they are.
    j.num("ratio", stored_bytes ? static_cast<double>(stored_pages * page_size()) / static_cast<double>(stored_bytes) : 0.0);
    j.integer("queue", pager.queue_depth()).integer("queue_cap", pager.queue_capacity());
    j.integer("busy", static_cast<std::uint64_t>(pager.busy_compressors()));
    j.integer("producer_waits", pager.queue_producer_waits());
    j.integer("private_bytes", ps.private_bytes).integer("working_set", ps.working_set).integer("os_faults", ps.os_page_faults);
    j.integer("region_bytes", pager.committed() * page_size());
    {
        Json s;
        s.integer("commit", sc.commit).integer("decommit", sc.decommit).integer("protect", sc.protect);
        s.integer("sem_wait", sc.sem_wait).integer("sem_release", sc.sem_release);
        j.raw("syscalls", s.done());
    }
    if (runner) {
        j.integer("accesses", runner->accesses_done).integer("corruptions", runner->corruptions);
        j.integer("phase", static_cast<std::uint64_t>(runner->phase.load()));
        std::string cp = "[";
        auto pages = runner->corrupt_pages();
        for (std::size_t i = 0; i < pages.size(); ++i) {
            if (i) cp += ',';
            cp += std::to_string(pages[i]);
        }
        j.raw("corrupt_pages", cp + "]");
    }
    return j.done();
}

// ------------------------------------------------------------ emitter

Emitter::Emitter(Pager& pager, WorkloadRunner* runner, int interval_ms)
    : pager_(pager), runner_(runner), interval_ms_(interval_ms), t0_(qpc_now()) {
    th_ = std::thread([this] {
        while (!stop_.load()) {
            Out::get().line(tick_json(pager_, runner_, qpc_to_ms(qpc_now() - t0_)));
            for (int waited = 0; waited < interval_ms_ && !stop_.load(); waited += 5) Sleep(5);
        }
    });
}

void Emitter::stop() {
    if (stop_.exchange(true)) return;
    if (th_.joinable()) th_.join();
    // Final tick so the dashboard sees the end state.
    Out::get().line(tick_json(pager_, runner_, qpc_to_ms(qpc_now() - t0_)));
}

Emitter::~Emitter() { stop(); }

}  // namespace pf
