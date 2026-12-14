#include "workloads/workload.hpp"

#include <algorithm>
#include <cstring>
#include <random>
#include <thread>

namespace pf {

const char* workload_name(WorkloadKind k) {
    switch (k) {
        case WorkloadKind::Seq: return "seq";
        case WorkloadKind::Random: return "random";
        case WorkloadKind::HotCold: return "hotcold";
        case WorkloadKind::Phase: return "phase";
        case WorkloadKind::Belady: return "belady";
        case WorkloadKind::RowMajor: return "rowmajor";
        case WorkloadKind::ColMajor: return "colmajor";
    }
    return "?";
}

bool parse_workload(const std::string& s, WorkloadKind& out) {
    static const std::pair<const char*, WorkloadKind> names[] = {
        {"seq", WorkloadKind::Seq},         {"random", WorkloadKind::Random},
        {"hotcold", WorkloadKind::HotCold}, {"phase", WorkloadKind::Phase},
        {"belady", WorkloadKind::Belady},   {"rowmajor", WorkloadKind::RowMajor},
        {"colmajor", WorkloadKind::ColMajor}};
    for (auto& n : names)
        if (s == n.first) { out = n.second; return true; }
    return false;
}

// ------------------------------------------------------------ initial data

namespace {
const char* kWords[16] = {"alpha",  "bravo", "charlie", "delta", "echo",   "foxtrot", "golf",  "hotel",
                          "india",  "juliet", "kilo",   "lima",  "mike",   "november", "oscar", "papa"};
constexpr std::uint32_t kSlotsPerRecord = 8;  // 64-byte records
}  // namespace

bool page_starts_zero(std::uint32_t page) { return page % 8 == 7; }  // 1 in 8 pages stays empty

std::uint64_t initial_value(std::uint32_t page, std::uint32_t slot) {
    if (page_starts_zero(page)) return 0;
    const std::uint32_t rec = slot / kSlotsPerRecord;
    const std::uint32_t field = slot % kSlotsPerRecord;
    const std::uint64_t id = static_cast<std::uint64_t>(page) * 64 + rec;
    switch (field) {
        case 0: return 0;                                  // counter (workloads increment it)
        case 1: return (id << 16) | ((id * 7) % 13);       // id + category
        case 2: case 3: {                                  // 16-byte name
            char name[16] = {};
            const char* w = kWords[(id * 31) % 16];
            std::memcpy(name, w, std::strlen(w));
            std::uint64_t v;
            std::memcpy(&v, name + (field - 2) * 8, 8);
            return v;
        }
        case 4: return 1000 + (id % 50) * 10;              // "price"
        default: return 0;                                 // padding
    }
}

// ------------------------------------------------------------ generators

namespace {

class Generator {
public:
    virtual ~Generator() = default;
    virtual bool next(Access& a) = 0;
};

// Shared helper for the record-based patterns: pick a page, a record, read/write.
class PatternGen : public Generator {
public:
    PatternGen(const WorkloadConfig& c, std::size_t lo, std::size_t hi, std::uint32_t seed)
        : c_(c), lo_(lo), n_(hi - lo), rng_(seed) {}

    bool next(Access& a) override {
        if (i_ >= c_.accesses || n_ == 0) return false;
        std::size_t local = 0;
        switch (c_.kind) {
            case WorkloadKind::Seq: local = i_ % n_; break;
            case WorkloadKind::Random: local = uni(n_); break;
            case WorkloadKind::HotCold: {
                std::size_t hot = std::max<std::size_t>(1, static_cast<std::size_t>(c_.hot_fraction * n_));
                local = coin(c_.hot_probability) ? uni(hot) : hot + uni(std::max<std::size_t>(1, n_ - hot)) ;
                if (local >= n_) local = n_ - 1;
                break;
            }
            case WorkloadKind::Phase: {
                std::size_t w = std::min(c_.phase_pages, n_);
                std::size_t start = ((i_ / std::max<std::uint64_t>(1, c_.phase_length)) * w) % n_;
                local = (start + uni(w)) % n_;
                break;
            }
            default: return false;
        }
        a.page = static_cast<std::uint32_t>(lo_ + local);
        a.slot = static_cast<std::uint32_t>(uni(64) * kSlotsPerRecord);  // a record's counter
        a.write = coin(c_.write_ratio);
        ++i_;
        return true;
    }

private:
    std::size_t uni(std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng_); }
    bool coin(double p) { return std::uniform_real_distribution<double>(0, 1)(rng_) < p; }
    const WorkloadConfig& c_;
    std::size_t lo_, n_;
    std::mt19937_64 rng_;
    std::uint64_t i_ = 0;
};

// The classic reference string used to show Belady's anomaly.
class BeladyGen : public Generator {
public:
    bool next(Access& a) override {
        static const std::uint32_t refs[] = {1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5};
        if (i_ >= sizeof(refs) / sizeof(refs[0])) return false;
        a.page = refs[i_++] - 1;
        a.slot = 0;
        a.write = false;
        return true;
    }

private:
    std::size_t i_ = 0;
};

// A 2D array where each row is exactly one page. Row-major order walks along
// a page before moving on (good locality); column-major order jumps to a new
// page on every access (terrible locality).
class MatrixGen : public Generator {
public:
    MatrixGen(const WorkloadConfig& c, std::size_t lo, std::size_t hi, bool row_major)
        : lo_(lo), rows_(hi - lo), cols_(std::min<std::size_t>(c.locality_cols, 512)), row_major_(row_major) {}
    bool next(Access& a) override {
        if (i_ >= rows_ * cols_) return false;
        std::size_t r = row_major_ ? i_ / cols_ : i_ % rows_;
        std::size_t col = row_major_ ? i_ % cols_ : i_ / rows_;
        a.page = static_cast<std::uint32_t>(lo_ + r);
        a.slot = static_cast<std::uint32_t>(col * (512 / cols_));
        a.write = true;
        ++i_;
        return true;
    }

private:
    std::size_t lo_, rows_, cols_;
    bool row_major_;
    std::size_t i_ = 0;
};

std::unique_ptr<Generator> make_gen(const WorkloadConfig& c, int tid, std::size_t lo, std::size_t hi) {
    switch (c.kind) {
        case WorkloadKind::Belady: return std::make_unique<BeladyGen>();
        case WorkloadKind::RowMajor: return std::make_unique<MatrixGen>(c, lo, hi, true);
        case WorkloadKind::ColMajor: return std::make_unique<MatrixGen>(c, lo, hi, false);
        default: return std::make_unique<PatternGen>(c, lo, hi, c.seed * 7919u + static_cast<std::uint32_t>(tid));
    }
}

void slice_of(const WorkloadConfig& c, int tid, std::size_t& lo, std::size_t& hi) {
    const std::size_t t = static_cast<std::size_t>(std::max(1, c.threads));
    lo = c.num_pages * static_cast<std::size_t>(tid) / t;
    hi = c.num_pages * static_cast<std::size_t>(tid + 1) / t;
}

}  // namespace

std::vector<std::uint32_t> workload_trace(const WorkloadConfig& cfg) {
    WorkloadConfig c = cfg;
    c.threads = 1;
    auto g = make_gen(c, 0, 0, c.num_pages);
    std::vector<std::uint32_t> refs;
    Access a{};
    while (g->next(a)) refs.push_back(a.page);
    return refs;
}

// ------------------------------------------------------------ runner

WorkloadRunner::WorkloadRunner(Pager& pager, const WorkloadConfig& cfg)
    : pager_(pager), cfg_(cfg), slots_per_page_(page_size() / sizeof(std::uint64_t)) {
    if (cfg_.num_pages > pager_.num_pages()) cfg_.num_pages = pager_.num_pages();
    if (cfg_.kind == WorkloadKind::Belady) {
        cfg_.threads = 1;
        cfg_.init_data = false;
    }
    if (cfg_.threads < 1) cfg_.threads = 1;
    expected_.assign(cfg_.num_pages * slots_per_page_, 0);
    corrupt_.reset(new std::atomic<std::uint8_t>[cfg_.num_pages]);
    for (std::size_t i = 0; i < cfg_.num_pages; ++i) corrupt_[i].store(0);
}

void WorkloadRunner::init_slice(std::size_t lo, std::size_t hi) {
    Pager::register_thread(lo, hi);
    std::vector<std::uint64_t> buf(slots_per_page_);
    for (std::size_t p = lo; p < hi; ++p) {
        if (page_starts_zero(static_cast<std::uint32_t>(p))) continue;  // leave it untouched
        for (std::size_t s = 0; s < slots_per_page_; ++s)
            buf[s] = initial_value(static_cast<std::uint32_t>(p), static_cast<std::uint32_t>(s));
        // memcpy into the region: user-mode writes, so they fault normally.
        std::memcpy(pager_.page_addr(p), buf.data(), page_size());
        std::memcpy(&expected_[p * slots_per_page_], buf.data(), page_size());
    }
}

void WorkloadRunner::init() {
    if (!cfg_.init_data) return;
    phase = 1;
    const std::int64_t t0 = qpc_now();
    std::vector<std::thread> ts;
    for (int t = 0; t < cfg_.threads; ++t) {
        std::size_t lo, hi;
        slice_of(cfg_, t, lo, hi);
        ts.emplace_back([this, lo, hi] { init_slice(lo, hi); });
    }
    for (auto& t : ts) t.join();
    init_ms_ = qpc_to_ms(qpc_now() - t0);
}

void WorkloadRunner::thread_body(int tid, RunResult* local) {
    std::size_t lo, hi;
    slice_of(cfg_, tid, lo, hi);
    Pager::register_thread(lo, hi);
    auto gen = make_gen(cfg_, tid, lo, hi);
    auto& st = pager_.stats();
    Access a{};
    std::uint64_t n = 0;
    std::uint64_t sink = 0;
    while (!cancel.load(std::memory_order_relaxed) && gen->next(a)) {
        volatile std::uint64_t* p =
            reinterpret_cast<volatile std::uint64_t*>(pager_.page_addr(a.page)) + a.slot;
        std::uint64_t& exp = expected_[static_cast<std::size_t>(a.page) * slots_per_page_ + a.slot];
        const std::uint64_t before = on_access ? st.major_faults.load() : 0;
        const std::uint64_t v = *p;  // may fault
        if (v != exp) {
            // A previous write to this slot was lost.
            corruptions.fetch_add(1, std::memory_order_relaxed);
            corrupt_[a.page].store(1, std::memory_order_relaxed);
            ++local->corruptions;
            exp = v;  // resynchronize and keep going
        }
        if (a.write) {
            *p = v + 1;
            exp = v + 1;
        } else {
            sink += v;
        }
        ++n;
        if ((n & 255) == 0) accesses_done.fetch_add(256, std::memory_order_relaxed);
        if (on_access) on_access(n - 1, a, st.major_faults.load() != before);
    }
    accesses_done.fetch_add(n & 255, std::memory_order_relaxed);
    local->accesses = n;
    (void)sink;
}

RunResult WorkloadRunner::run() {
    auto& st = pager_.stats();
    const std::uint64_t maj0 = st.major_faults, min0 = st.minor_faults, ev0 = st.evictions,
                        dr0 = st.direct_reclaims, as0 = st.async_evictions, wt0 = st.evict_waits;
    phase = 2;
    std::vector<RunResult> locals(static_cast<std::size_t>(cfg_.threads));
    const std::int64_t t0 = qpc_now();
    if (cfg_.threads == 1) {
        thread_body(0, &locals[0]);
    } else {
        std::vector<std::thread> ts;
        for (int t = 0; t < cfg_.threads; ++t) ts.emplace_back([this, t, &locals] { thread_body(t, &locals[static_cast<std::size_t>(t)]); });
        for (auto& t : ts) t.join();
    }
    RunResult r;
    r.run_ms = qpc_to_ms(qpc_now() - t0);
    r.init_ms = init_ms_;
    for (auto& l : locals) {
        r.accesses += l.accesses;
        r.corruptions += l.corruptions;
    }
    r.major_faults = st.major_faults - maj0;
    r.minor_faults = st.minor_faults - min0;
    r.evictions = st.evictions - ev0;
    r.direct_reclaims = st.direct_reclaims - dr0;
    r.async_evictions = st.async_evictions - as0;
    r.evict_waits = st.evict_waits - wt0;
    phase = 3;
    return r;
}

std::vector<std::uint32_t> WorkloadRunner::corrupt_pages() const {
    std::vector<std::uint32_t> v;
    for (std::size_t i = 0; i < cfg_.num_pages; ++i)
        if (corrupt_[i].load(std::memory_order_relaxed)) v.push_back(static_cast<std::uint32_t>(i));
    return v;
}

}  // namespace pf
