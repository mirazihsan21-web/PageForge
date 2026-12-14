#include "vm/pager.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#include "vm/sys.hpp"

namespace pf {

namespace {

std::atomic<Pager*> g_active{nullptr};

// Per-thread handler state. Workload threads call Pager::register_thread()
// first so that any lazily-allocated TLS exists before the first fault.
thread_local bool tls_in_handler = false;
thread_local DWORD64 tls_last_rip = 0;
thread_local std::uintptr_t tls_last_addr[2] = {0, 0};
thread_local unsigned tls_repeat = 0;
// Prefetch: the pages this thread owns, and its sequential-fault detector.
thread_local std::size_t tls_own_lo = 0, tls_own_hi = 0;
thread_local std::int64_t tls_seq_next = -1;
thread_local unsigned tls_seq_run = 0;

constexpr unsigned kLivelockRepeats = 2000;
constexpr std::size_t kMaxWindow = 64;           // largest prefetch window
constexpr std::uint8_t kRawHintSkips = 7;        // evictions to skip LZ4 after it failed once
constexpr double kDispatchNs = 1500.0;           // trap + exception dispatch, outside our timer

bool is_absent(PageState s) {
    return s == PageState::Untouched || s == PageState::Compressed || s == PageState::Zero;
}

}  // namespace

char state_char(PageState s) {
    switch (s) {
        case PageState::Untouched: return '.';
        case PageState::Resident: return 'R';
        case PageState::RefCleared: return 'r';
        case PageState::Evicting: return 'E';
        case PageState::Compressed: return 'C';
        case PageState::Zero: return 'Z';
        case PageState::FaultingIn: return 'F';
    }
    return '?';
}

void precise_delay_us(unsigned us) {
    if (us == 0) return;
    if (us >= 3000) {
        Sleep(us / 1000);
        return;
    }
    const std::int64_t end = qpc_now() + static_cast<std::int64_t>(us * qpc_freq() / 1e6);
    while (qpc_now() < end) YieldProcessor();
}

// ---------------------------------------------------------------- histogram

void LatencyHistogram::record(double us) {
    std::size_t i = us < 0 ? 0 : static_cast<std::size_t>(us / kWidthUs);
    if (i > kBuckets) i = kBuckets;
    b[i].fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t LatencyHistogram::count() const {
    std::uint64_t n = 0;
    for (auto& x : b) n += x.load(std::memory_order_relaxed);
    return n;
}

double LatencyHistogram::percentile(double p) const {
    std::uint64_t n = count();
    if (n == 0) return 0.0;
    std::uint64_t target = static_cast<std::uint64_t>(p * static_cast<double>(n - 1)) + 1;
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i <= kBuckets; ++i) {
        seen += b[i].load(std::memory_order_relaxed);
        if (seen >= target) return (static_cast<double>(i) + 0.5) * kWidthUs;
    }
    return kBuckets * kWidthUs;
}

void LatencyHistogram::reset() {
    for (auto& x : b) x.store(0, std::memory_order_relaxed);
}

// ---------------------------------------------------------------- lifecycle

Pager::Pager(const PagerConfig& cfg) : cfg_(cfg), store_(cfg.compress) {
    if (cfg_.num_pages == 0) throw std::invalid_argument("num_pages must be > 0");
    if (cfg_.frames == 0) throw std::invalid_argument("frames must be > 0");
    if (cfg_.frames < kMinFrames && !cfg_.allow_tiny_budget)
        throw std::invalid_argument("frames must be >= 8 (minimum frames; one instruction can touch several pages)");
    if (cfg_.frames > cfg_.num_pages) cfg_.frames = cfg_.num_pages;
    if (cfg_.evict_batch < 1) cfg_.evict_batch = 1;
    if (cfg_.evict_batch > kMaxWindow) cfg_.evict_batch = kMaxWindow;
    if (cfg_.prefetch_max > kMaxWindow) cfg_.prefetch_max = kMaxWindow;
    if (cfg_.prefetch_max < 1) cfg_.prefetch_max = 1;
    if (cfg_.min_frames == 0) cfg_.min_frames = std::max<std::size_t>(kMinFrames, cfg_.frames / 64);
    if (cfg_.min_frames > cfg_.frames) cfg_.min_frames = cfg_.frames;

    // Auto-tune starts at the cap and shrinks while that costs no speed.
    limit_ = cfg_.frames;
    cap_ = cfg_.frames;

    Pager* expected = nullptr;
    if (!g_active.compare_exchange_strong(expected, this))
        throw std::runtime_error("only one Pager may be active at a time");

    region_bytes_ = cfg_.num_pages * page_size();
    base_ = static_cast<std::uint8_t*>(sys::reserve(region_bytes_));
    if (!base_) {
        g_active = nullptr;
        throw std::runtime_error("VirtualAlloc(MEM_RESERVE) failed");
    }
    states_.reset(new std::atomic<std::uint8_t>[cfg_.num_pages]);
    for (std::size_t i = 0; i < cfg_.num_pages; ++i) states_[i].store(0);
    stored_.resize((cfg_.num_pages + kLeafPages - 1) / kLeafPages);
    if (cfg_.skip_incompressible) {
        raw_hint_.reset(new std::atomic<std::uint8_t>[cfg_.num_pages]);
        for (std::size_t i = 0; i < cfg_.num_pages; ++i) raw_hint_[i].store(0);
    }

    // The policy is sized for the cap; under auto_tune it holds fewer pages.
    policy_ = make_policy(cfg_.policy, cfg_.frames, cfg_.seed);
    policy_->set_ref_cleared_hook([this](std::uint32_t p) { on_ref_cleared(p); });

    // First = 1: our handler runs before any other vectored handler.
    veh_handle_ = AddVectoredExceptionHandler(1, &Pager::veh_entry);
    if (!veh_handle_) {
        sys::release(base_);
        g_active = nullptr;
        throw std::runtime_error("AddVectoredExceptionHandler failed");
    }
    if (cfg_.compressor_threads > 0) start_background();
    if (cfg_.auto_tune) tuner_ = std::thread([this] { tuner_loop(); });
}

Pager::~Pager() {
    tuner_stop_ = true;
    if (tuner_.joinable()) tuner_.join();
    stop_background();
    if (veh_handle_) RemoveVectoredExceptionHandler(veh_handle_);
    if (base_) sys::release(base_);
    for (auto& leaf : stored_)
        if (leaf)
            for (std::size_t i = 0; i < kLeafPages; ++i) store_.drop(leaf[i]);
    if (kswapd_wake_) CloseHandle(kswapd_wake_);
    g_active = nullptr;
}

void Pager::register_thread() {
    tls_in_handler = false;
    tls_last_rip = 0;
    tls_last_addr[0] = tls_last_addr[1] = 0;
    tls_repeat = 0;
    tls_own_lo = tls_own_hi = 0;
    tls_seq_next = -1;
    tls_seq_run = 0;
}

void Pager::register_thread(std::size_t lo, std::size_t hi) {
    register_thread();
    tls_own_lo = lo;
    tls_own_hi = hi;
}

void Pager::snapshot_frames(std::vector<std::int64_t>& frames, std::int64_t& hand) {
    AcquireSRWLockShared(&lock_);
    frames = policy_->frames();
    hand = policy_->hand();
    ReleaseSRWLockShared(&lock_);
}

// ---------------------------------------------------------------- fault path

LONG CALLBACK Pager::veh_entry(PEXCEPTION_POINTERS info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    Pager* p = g_active.load(std::memory_order_acquire);
    if (!p) return EXCEPTION_CONTINUE_SEARCH;
    return p->handle_fault(info);
}

LONG Pager::handle_fault(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* er = info->ExceptionRecord;
    if (er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const auto addr = static_cast<std::uintptr_t>(er->ExceptionInformation[1]);
    const auto lo = reinterpret_cast<std::uintptr_t>(base_);
    if (addr < lo || addr >= lo + region_bytes_) return EXCEPTION_CONTINUE_SEARCH;  // not ours
    // A fault while already inside the handler means a bug: let it crash
    // normally instead of deadlocking.
    if (tls_in_handler) return EXCEPTION_CONTINUE_SEARCH;

    // Livelock guard: an instruction whose operand straddles pages can need
    // several pages at once. If the same instruction keeps faulting on the
    // same one or two addresses, the budget is too small to ever satisfy it.
    const DWORD64 rip = info->ContextRecord->Rip;
    const std::uintptr_t pg = addr & ~(static_cast<std::uintptr_t>(page_size()) - 1);
    if (rip == tls_last_rip && (pg == tls_last_addr[0] || pg == tls_last_addr[1])) {
        if (++tls_repeat > kLivelockRepeats) {
            std::fprintf(stderr,
                         "PageForge: livelock detected at rip=%p addr=%p - the frame budget is too small "
                         "for one instruction (it needs more pages than there are frames).\n",
                         reinterpret_cast<void*>(rip), reinterpret_cast<void*>(addr));
            std::fflush(stderr);
            ExitProcess(kLivelockExitCode);
        }
    } else {
        tls_repeat = 0;
    }
    tls_last_rip = rip;
    tls_last_addr[1] = tls_last_addr[0];
    tls_last_addr[0] = pg;

    tls_in_handler = true;
    const std::int64_t t0 = qpc_now();
    const auto page = static_cast<std::uint32_t>((addr - lo) / page_size());
    const bool is_write = er->ExceptionInformation[0] == 1;
    if (is_write) stats_.write_faults.fetch_add(1, std::memory_order_relaxed);

    bool waited = false;
    AcquireSRWLockExclusive(&lock_);
    for (;;) {
        const PageState st = state(page);
        if (st == PageState::Resident) {
            // Someone already fixed it up (e.g. after we waited). Just retry.
            ReleaseSRWLockExclusive(&lock_);
            tls_in_handler = false;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (st == PageState::RefCleared) {
            // MINOR fault: the page is in RAM; we only revoked access to learn
            // that it was used. Set the reference bit and give access back.
            set_state(page, PageState::Resident);
            sys::protect(page_addr(page), page_size(), PAGE_READWRITE);
            policy_->on_reference(page);
            stats_.minor_faults.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&lock_);
            tls_in_handler = false;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (st == PageState::Evicting || st == PageState::FaultingIn) {
            // The page is mid-eviction (it is read-only, and this was a write)
            // or mid-fault-in. Wait until that finishes, then look again.
            if (!waited) stats_.evict_waits.fetch_add(1, std::memory_order_relaxed);
            waited = true;
            SleepConditionVariableSRW(&changed_, &lock_, INFINITE, 0);
            continue;
        }
        break;  // Untouched / Compressed / Zero -> MAJOR fault
    }

    // MAJOR fault.
    //
    // Prefetch (fault-around): when this thread has faulted on consecutive
    // pages, it is probably reading in order. Bring in the next pages as well,
    // with ONE VirtualAlloc call, so the following accesses do not fault. The
    // window doubles while the run continues (4, 8, 16, 32 ...), like Linux
    // readahead. Only pages this thread owns are prefetched.
    std::size_t want = 1;
    const bool own = page >= tls_own_lo && page < tls_own_hi;
    if (cfg_.prefetch && own) {
        if (tls_seq_next == static_cast<std::int64_t>(page)) ++tls_seq_run;
        else tls_seq_run = 0;
        if (tls_seq_run >= 2) {
            std::size_t w = std::size_t{1} << std::min<unsigned>(tls_seq_run, 6);
            w = std::min({w, cfg_.prefetch_max, std::max<std::size_t>(1, limit_.load() / 4)});
            std::size_t n = 1;
            while (n < w && page + n < tls_own_hi && is_absent(state(page + n))) ++n;
            want = n;
        }
    }

    // Make sure `want` frames are free. If not, this thread evicts victims
    // itself (direct reclaim). With evict_batch > 1 it evicts several at once,
    // so the next faults find a free frame and neighbouring victims share
    // system calls.
    std::vector<Victim> victims;
    for (;;) {
        const std::size_t lim = limit_.load(std::memory_order_relaxed);
        want = std::min(want, std::max<std::size_t>(1, lim / 4));
        const std::size_t c = committed_.load(std::memory_order_relaxed);
        if (c + want <= lim) break;
        std::size_t need = c + want - lim;
        if (need < cfg_.evict_batch) need = std::min(cfg_.evict_batch, c);
        victims.clear();
        while (victims.size() < need) {
            std::int64_t v = policy_->pick_victim();
            if (v == kNoVictim) break;
            victims.push_back({static_cast<std::uint32_t>(v), begin_evict_locked(static_cast<std::uint32_t>(v))});
        }
        if (victims.empty()) {
            // Every frame is in transit (being evicted by the compressor pool
            // or faulted in by another thread). Wait for one to finish.
            SleepConditionVariableSRW(&changed_, &lock_, INFINITE, 0);
            continue;
        }
        ReleaseSRWLockExclusive(&lock_);
        evict_many(victims);
        stats_.direct_reclaims.fetch_add(victims.size(), std::memory_order_relaxed);
        AcquireSRWLockExclusive(&lock_);
    }
    if (!is_absent(state(page))) {
        // Another thread brought it in while we were evicting: just retry.
        ReleaseSRWLockExclusive(&lock_);
        tls_in_handler = false;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    {
        std::size_t n = 1;
        while (n < want && is_absent(state(page + n))) ++n;
        want = n;
    }

    PageState olds[kMaxWindow];
    StoredPage sps[kMaxWindow];
    for (std::size_t i = 0; i < want; ++i) {
        olds[i] = state(page + i);
        set_state(page + i, PageState::FaultingIn);
        sps[i] = take_stored(page + i);
    }
    committed_.fetch_add(want, std::memory_order_relaxed);
    maybe_wake_kswapd_locked();
    ReleaseSRWLockExclusive(&lock_);

    // Bring the pages into RAM with one system call. Freshly committed memory
    // is zero-filled by the OS, so Untouched and Zero pages need no more work.
    std::uint8_t* a = page_addr(page);
    if (!sys::commit(a, want * page_size(), PAGE_READWRITE)) {
        std::fprintf(stderr, "PageForge: VirtualAlloc(MEM_COMMIT) failed (%lu)\n", GetLastError());
        ExitProcess(3);
    }
    for (std::size_t i = 0; i < want; ++i)
        if (olds[i] == PageState::Compressed || olds[i] == PageState::Zero) store_.take(sps[i], a + i * page_size());

    AcquireSRWLockExclusive(&lock_);
    for (std::size_t i = 0; i < want; ++i) {
        set_state(page + i, PageState::Resident);
        policy_->on_insert(static_cast<std::uint32_t>(page + i));
    }
    WakeAllConditionVariable(&changed_);
    ReleaseSRWLockExclusive(&lock_);
    if (cfg_.prefetch && own) tls_seq_next = static_cast<std::int64_t>(page + want);

    const std::int64_t dt = qpc_now() - t0;
    stats_.major_faults.fetch_add(1, std::memory_order_relaxed);
    if (want > 1) stats_.prefetched.fetch_add(want - 1, std::memory_order_relaxed);
    stats_.major_fault_ns.fetch_add(static_cast<std::uint64_t>(qpc_to_us(dt) * 1000.0), std::memory_order_relaxed);
    stats_.latency.record(qpc_to_us(dt));
    tls_in_handler = false;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// ---------------------------------------------------------------- eviction

PageState Pager::begin_evict_locked(std::uint32_t page) {
    PageState prev = state(page);
    set_state(page, PageState::Evicting);
    policy_->on_remove(page);
    ++evicting_;
    return prev;
}

bool Pager::should_compress(std::uint32_t page) {
    if (!raw_hint_) return true;
    std::uint8_t v = raw_hint_[page].load(std::memory_order_relaxed);
    if (v == 0) return true;
    raw_hint_[page].store(static_cast<std::uint8_t>(v - 1), std::memory_order_relaxed);
    return false;
}

void Pager::note_stored(std::uint32_t page, const StoredPage& sp, bool tried) {
    // LZ4 was tried and the page did not shrink: skip the attempt for the next
    // few evictions of this page (then try again, in case its data changed).
    if (raw_hint_ && tried && sp.raw && store_.compress_enabled())
        raw_hint_[page].store(kRawHintSkips, std::memory_order_relaxed);
}

void Pager::evict_page(std::uint32_t page, PageState prev) {
    void* a = page_addr(page);
    if (!cfg_.sabotage) {
        // SAFE PROTOCOL step 1: make the page read-only. From now on a writer
        // faults and waits (state == Evicting) instead of writing into a page
        // whose snapshot we are taking. Reads may continue.
        sys::protect(a, page_size(), PAGE_READONLY);
    } else if (prev == PageState::RefCleared) {
        // Sabotage skips step 1; we only need the page readable to copy it.
        sys::protect(a, page_size(), PAGE_READWRITE);
    }
    // Step 2: snapshot + compress into the store.
    const bool tried = should_compress(page);
    StoredPage sp = store_.put(a, tried);
    // Sabotage: writes landing in this window go into RAM that is about to be
    // thrown away -> lost updates the workload will detect.
    if (cfg_.sabotage) precise_delay_us(cfg_.race_window_us);
    // Step 3: give the RAM back.
    sys::decommit(a, page_size());

    AcquireSRWLockExclusive(&lock_);
    note_stored(page, sp, tried);
    set_stored(page, sp);
    set_state(page, sp.zero ? PageState::Zero : PageState::Compressed);
    committed_.fetch_sub(1, std::memory_order_relaxed);
    --evicting_;
    stats_.evictions.fetch_add(1, std::memory_order_relaxed);
    WakeAllConditionVariable(&changed_);
    ReleaseSRWLockExclusive(&lock_);
}

void Pager::evict_many(std::vector<Victim>& vs) {
    if (vs.empty()) return;
    if (vs.size() == 1 || cfg_.sabotage) {
        for (const auto& v : vs) evict_page(v.page, v.prev);
        return;
    }
    // Same safe protocol as evict_page, but pages next to each other share one
    // VirtualProtect and one VirtualFree call.
    std::sort(vs.begin(), vs.end(), [](const Victim& x, const Victim& y) { return x.page < y.page; });
    const std::size_t ps = page_size();
    auto for_runs = [&](auto fn) {
        std::size_t i = 0;
        while (i < vs.size()) {
            std::size_t j = i + 1;
            while (j < vs.size() && vs[j].page == vs[j - 1].page + 1) ++j;
            fn(vs[i].page, j - i);
            i = j;
        }
    };
    for_runs([&](std::uint32_t first, std::size_t n) { sys::protect(page_addr(first), n * ps, PAGE_READONLY); });
    StoredPage sps[kMaxWindow * 2];
    bool tried[kMaxWindow * 2];
    std::vector<StoredPage> sps_big;
    std::vector<char> tried_big;
    StoredPage* sp = sps;
    bool* tr = tried;
    if (vs.size() > kMaxWindow * 2) {
        sps_big.resize(vs.size());
        tried_big.resize(vs.size());
        sp = sps_big.data();
        tr = reinterpret_cast<bool*>(tried_big.data());
    }
    for (std::size_t i = 0; i < vs.size(); ++i) {
        tr[i] = should_compress(vs[i].page);
        sp[i] = store_.put(page_addr(vs[i].page), tr[i]);
    }
    for_runs([&](std::uint32_t first, std::size_t n) { sys::decommit(page_addr(first), n * ps); });

    AcquireSRWLockExclusive(&lock_);
    for (std::size_t i = 0; i < vs.size(); ++i) {
        const std::uint32_t p = vs[i].page;
        note_stored(p, sp[i], tr[i]);
        set_stored(p, sp[i]);
        set_state(p, sp[i].zero ? PageState::Zero : PageState::Compressed);
    }
    committed_.fetch_sub(vs.size(), std::memory_order_relaxed);
    evicting_ -= vs.size();
    stats_.evictions.fetch_add(vs.size(), std::memory_order_relaxed);
    stats_.batch_evictions.fetch_add(1, std::memory_order_relaxed);
    WakeAllConditionVariable(&changed_);
    ReleaseSRWLockExclusive(&lock_);
}

void Pager::on_ref_cleared(std::uint32_t page) {
    // Called by the Clock policy (lock_ held) when it clears a reference bit.
    // Revoke access so the next touch tells us the page was used again.
    if (state(page) != PageState::Resident) return;
    set_state(page, PageState::RefCleared);
    sys::protect(page_addr(page), page_size(), PAGE_NOACCESS);
}

// ---------------------------------------------------------------- auto-tune

// Self-tuning RAM limit: find the SMALLEST limit that keeps the program as fast.
//
// Metric: "useful work per fault" W = (time NOT spent in fault handling) /
// (number of faults), measured every interval. With less RAM the same work
// causes more faults, so W drops - and unlike "fraction of time in faults"
// it still moves when the program is already fault-bound (95% in faults).
//
// Starting at the cap, the tuner:
//  * tries a 10% smaller limit and keeps it if W drops by less than 8% from
//    just before the trial AND by less than 15% from W at the start of
//    this shrinking streak (so small steps cannot add up to a big loss); otherwise it
//    undoes the shrink and waits ~0.6 s. Walking DOWN finds the edge of a
//    thrashing cliff (walking up in small steps cannot see a cliff that is
//    more than one step away);
//  * if W later falls far below the reference (a new phase needs more RAM),
//    tries a 25% bigger limit and keeps it only if W improves by >= 15% -
//    RAM that does not buy speed is given back.
// An interval with almost no faults counts as "cheap": shrinking is free.
void Pager::tuner_loop() {
    std::uint64_t last_ns = stats_.major_fault_ns.load();
    std::uint64_t last_faults = stats_.major_faults.load() + stats_.minor_faults.load();
    std::int64_t t_last = qpc_now();
    std::vector<Victim> victims;
    enum class Trial { None, Shrink, Grow } trial = Trial::None;
    constexpr double kCheap = 1e18;  // W for an interval with (almost) no faults
    double w_before = 0;        // W before the trial
    double w_ref = -1;          // W at the start of the current streak (-1 = unset)
    std::size_t lim_before = 0;
    int cooldown = 0;           // intervals to wait before the next trial
    int settle = 0;             // intervals to skip after a change
    const int cooldown_n = std::max(1, 600 / std::max(1, cfg_.tune_interval_ms));  // ~0.6 s
    const bool debug = std::getenv("PF_TUNE_DEBUG") != nullptr;

    auto shrink_to = [&](std::size_t target) {
        limit_ = target;
        evict_down_to(target);
    };

    while (!tuner_stop_.load()) {
        Sleep(static_cast<DWORD>(cfg_.tune_interval_ms));
        if (tuner_stop_.load()) break;
        const std::int64_t now = qpc_now();
        const double window_ns = qpc_to_us(now - t_last) * 1000.0;
        const std::uint64_t ns = stats_.major_fault_ns.load();
        const std::uint64_t faults = stats_.major_faults.load() + stats_.minor_faults.load();
        const std::uint64_t df = faults - last_faults;
        const double fault_ns = static_cast<double>(ns - last_ns) + static_cast<double>(df) * kDispatchNs;
        last_ns = ns;
        last_faults = faults;
        t_last = now;
        if (window_ns <= 0) continue;
        const double frac = std::min(1.0, fault_ns / window_ns);
        last_frac_.store(frac, std::memory_order_relaxed);
        const bool cheap = frac < cfg_.pff_low || df < 20;
        const double w = cheap ? kCheap : std::max(0.0, window_ns - fault_ns) / static_cast<double>(df);
        if (debug)
            std::fprintf(stderr, "tune: frac=%.3f W=%.0fns ref=%.0f lim=%zu trial=%d cool=%d\n", frac,
                         cheap ? -1.0 : w, w_ref, limit_.load(), static_cast<int>(trial), cooldown);
        if (settle > 0) { --settle; continue; }
        const std::size_t cap = cap_.load();
        if (cap_changed_.exchange(false) || cap >= cfg_.num_pages) {
            // The cap moved (memory pressure changed) or there is no pressure
            // at all: forget the current experiment. With no pressure there is
            // nothing to save, so the tuner stays idle.
            trial = Trial::None;
            w_ref = -1;
            continue;
        }
        const std::size_t lim = limit_.load();

        // 1. Judge the last trial.
        if (trial == Trial::Shrink && (w < w_before * 0.92 || w < w_ref * 0.85)) {
            limit_ = std::min(lim_before, cap_.load());  // undo: that RAM was needed
            stats_.tune_rejects.fetch_add(1, std::memory_order_relaxed);
            trial = Trial::None;
            w_ref = -1;
            cooldown = cooldown_n;
            settle = 1;
            continue;
        }
        if (trial == Trial::Grow) {
            if (!cheap && w < w_before * 1.15) {
                shrink_to(lim_before);  // undo: the extra RAM did not buy speed
                stats_.tune_rejects.fetch_add(1, std::memory_order_relaxed);
                trial = Trial::None;
                cooldown = cooldown_n;
                settle = 1;
                continue;
            }
            w_ref = w;  // the grow paid off: new reference
        }
        trial = Trial::None;
        // Reference = W just before the first shrink of this streak (a reject
        // resets it, so a new phase gets a fresh reference).
        if (w_ref < 0 || (w_ref >= kCheap && !cheap)) w_ref = w;
        if (cooldown > 0) { --cooldown; continue; }

        // 2. Start the next trial.
        if (!cheap && frac > cfg_.pff_high && lim < cap && w < w_ref * 0.70) {
            w_before = w;
            lim_before = lim;
            trial = Trial::Grow;
            limit_ = std::min(cap, std::max(lim + kMinFrames, lim + lim / 4));
            stats_.tune_grows.fetch_add(1, std::memory_order_relaxed);
            settle = 1;
        } else if (lim > cfg_.min_frames) {
            w_before = w;
            lim_before = lim;
            trial = Trial::Shrink;
            shrink_to(std::max(cfg_.min_frames, lim - std::max<std::size_t>(1, lim / 10)));
            stats_.tune_shrinks.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
void Pager::evict_down_to(std::size_t target) {
    // In chunks of 64: each chunk's RAM is given back before the next chunk is
    // compressed, so RAM use never overshoots while a big squeeze is handled.
    std::vector<Victim> victims;
    for (;;) {
        victims.clear();
        AcquireSRWLockExclusive(&lock_);
        while (victims.size() < 64 && committed_.load() > victims.size() + target) {
            std::int64_t v = policy_->pick_victim();
            if (v == kNoVictim) break;
            victims.push_back({static_cast<std::uint32_t>(v), begin_evict_locked(static_cast<std::uint32_t>(v))});
        }
        ReleaseSRWLockExclusive(&lock_);
        if (victims.empty()) return;
        evict_many(victims);  // safe protocol: an owner that writes meanwhile just waits
    }
}

// ---------------------------------------------------------------- automatic mode

void Pager::set_cap(std::size_t frames) {
    frames = std::max(cfg_.min_frames, std::min(frames, cfg_.frames));
    cap_ = frames;
    limit_ = frames;  // the tuner may lower it again while under pressure
    cap_changed_ = true;
    if (committed_.load() > frames) evict_down_to(frames);
}

void Pager::prefault_all() {
    AcquireSRWLockExclusive(&lock_);
    if (!sys::commit(base_, region_bytes_, PAGE_READWRITE)) {
        ReleaseSRWLockExclusive(&lock_);
        throw std::runtime_error("VirtualAlloc(MEM_COMMIT) of the whole region failed");
    }
    std::size_t n = 0;
    for (std::size_t p = 0; p < cfg_.num_pages; ++p) {
        if (state(p) != PageState::Untouched) continue;
        set_state(p, PageState::Resident);
        policy_->on_insert(static_cast<std::uint32_t>(p));
        ++n;
    }
    committed_.fetch_add(n);
    ReleaseSRWLockExclusive(&lock_);
}

std::size_t Pager::prefault_range(std::size_t first, std::size_t count) {
    if (first >= cfg_.num_pages) return 0;
    count = std::min(count, cfg_.num_pages - first);
    std::size_t done = 0;
    AcquireSRWLockExclusive(&lock_);
    {  // only while the pages fit under the current RAM limit
        std::size_t p = first;
        const std::size_t end = first + count;
        while (p < end) {
            if (state(p) != PageState::Untouched) { ++p; continue; }
            std::size_t q = p;
            while (q < end && state(q) == PageState::Untouched &&
                   committed_.load() + (q - p) + 1 <= limit_.load())
                ++q;
            if (q == p) break;  // limit reached
            if (!sys::commit(page_addr(p), (q - p) * page_size(), PAGE_READWRITE)) break;
            for (std::size_t i = p; i < q; ++i) {
                set_state(i, PageState::Resident);
                policy_->on_insert(static_cast<std::uint32_t>(i));
            }
            committed_.fetch_add(q - p);
            done += q - p;
            p = q;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
    return done;
}

void Pager::compact_store() {
    if (!store_.begin_compact()) return;
    // A block may be moved only while its table entry is protected by lock_.
    // Pages in transit are not in the table, so they are never touched. One
    // leaf at a time: a fault never waits for more than 1024 entries.
    for (auto& leaf : stored_) {
        AcquireSRWLockExclusive(&lock_);
        if (leaf)
            for (std::size_t i = 0; i < kLeafPages; ++i) store_.relocate(leaf[i]);
        ReleaseSRWLockExclusive(&lock_);
    }
    store_.end_compact();
}

void Pager::discard(std::size_t first, std::size_t count) {
    if (first >= cfg_.num_pages) return;
    count = std::min(count, cfg_.num_pages - first);
    AcquireSRWLockExclusive(&lock_);
    for (std::size_t p = first; p < first + count; ++p) {
        PageState st = state(p);
        while (st == PageState::Evicting || st == PageState::FaultingIn) {
            SleepConditionVariableSRW(&changed_, &lock_, INFINITE, 0);  // a background eviction is finishing
            st = state(p);
        }
        if (st == PageState::Resident || st == PageState::RefCleared) {
            policy_->on_remove(static_cast<std::uint32_t>(p));
            sys::decommit(page_addr(p), page_size());
            committed_.fetch_sub(1);
        } else if (st == PageState::Compressed || st == PageState::Zero) {
            StoredPage sp = take_stored(p);
            store_.drop(sp);
        }
        if (raw_hint_) raw_hint_[p].store(0, std::memory_order_relaxed);
        set_state(p, PageState::Untouched);
    }
    WakeAllConditionVariable(&changed_);
    ReleaseSRWLockExclusive(&lock_);
}

}  // namespace pf
