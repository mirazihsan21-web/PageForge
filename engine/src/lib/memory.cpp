#include "lib/memory.hpp"

#include <algorithm>
#include <stdexcept>

#include "vm/sys.hpp"

namespace pf {

const char* mem_mode_name(MemMode m) {
    switch (m) {
        case MemMode::Off: return "off";
        case MemMode::Fixed: return "fixed";
        case MemMode::Auto: return "auto";
    }
    return "?";
}

bool parse_mem_mode(const std::string& s, MemMode& out) {
    if (s == "off") out = MemMode::Off;
    else if (s == "fixed") out = MemMode::Fixed;
    else if (s == "auto") out = MemMode::Auto;
    else return false;
    return true;
}

Memory::Memory(const MemoryOptions& opt) : opt_(opt) {
    const std::size_t ps = page_size();
    if (opt_.bytes == 0) throw std::invalid_argument("Memory: bytes must be > 0");
    const std::size_t pages = (opt_.bytes + ps - 1) / ps + 1;  // +1 page for alignment slack
    bytes_ = pages * ps;
    if (opt_.mode == MemMode::Off) {
        // Baseline: ordinary committed memory, exactly what new/malloc would use.
        base_ = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, bytes_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!base_) throw std::runtime_error("VirtualAlloc failed");
    } else {
        PagerConfig pc;
        pc.num_pages = pages;
        // Fixed: the given cap. Auto: the cap is the whole region; memory
        // pressure lowers it later (set_cap).
        pc.frames = opt_.mode == MemMode::Auto ? pages
                                               : std::max<std::size_t>(kMinFrames, std::min(pages, opt_.ram_cap_bytes / ps));
        pc.policy = opt_.policy;
        pc.compress = opt_.compress;
        if (opt_.mode == MemMode::Auto) {
            pc.auto_tune = true;
            pc.prefetch = true;
            pc.evict_batch = 16;
            pc.skip_incompressible = true;
        }
        if (opt_.prefetch >= 0) pc.prefetch = opt_.prefetch != 0;
        if (opt_.skip_incompressible >= 0) pc.skip_incompressible = opt_.skip_incompressible != 0;
        if (opt_.auto_tune >= 0) pc.auto_tune = opt_.auto_tune != 0;
        if (opt_.evict_batch > 0) pc.evict_batch = opt_.evict_batch;
        if (opt_.min_ram_bytes) pc.min_frames = std::max<std::size_t>(kMinFrames, opt_.min_ram_bytes / ps);
        pager_ = std::make_unique<Pager>(pc);
        base_ = pager_->base();
        if (opt_.mode == MemMode::Auto) {
            sim_free_ = opt_.simulated_free_bytes;
            const std::size_t b = compute_budget();
            budget_ = b;
            const std::size_t f = frames_for(b);
            if (f < pages) pager_->set_cap(f);
            else if (opt_.prefault) pager_->prefault_all();  // plenty of RAM: stay out of the way
        }
    }
    sys::reset_counters();  // syscall counts in report() are for this Memory only
    sampler_ = std::thread([this] { sampler_loop(); });
    if (opt_.mode == MemMode::Auto) {
        wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        monitor_ = std::thread([this] { monitor_loop(); });
    }
}

Memory::~Memory() {
    stop_ = true;
    if (sampler_.joinable()) sampler_.join();
    if (wake_) SetEvent(wake_);
    if (monitor_.joinable()) monitor_.join();
    if (wake_) CloseHandle(wake_);
    pager_.reset();
    if (opt_.mode == MemMode::Off && base_) VirtualFree(base_, 0, MEM_RELEASE);
}

void* Memory::alloc_bytes(std::size_t n, std::size_t align) {
    std::size_t at = (used_ + align - 1) / align * align;
    if (at + n > bytes_) throw std::bad_alloc();
    used_ = at + n;
    return base_ + at;
}

void Memory::register_this_thread() {
    if (pager_) Pager::register_thread(0, pager_->num_pages());
}

std::size_t Memory::ram_in_use() const {
    if (!pager_) return bytes_;
    return pager_->committed() * page_size() + pager_->store().held_bytes();
}

std::size_t Memory::ram_limit() const {
    if (!pager_) return bytes_;
    return pager_->frames() * page_size();
}

void Memory::sampler_loop() {
    while (!stop_.load()) {
        const double r = static_cast<double>(ram_in_use());
        sum_ram_.store(sum_ram_.load() + r);
        if (r > peak_ram_.load()) peak_ram_.store(r);
        samples_.fetch_add(1);
        Sleep(5);
    }
}

// RAM this Memory may use in total (pages in RAM + compressed copies).
std::size_t Memory::compute_budget() const {
    const std::size_t ext = external_.load();
    std::size_t total;  // RAM the whole program may hold (this Memory + external)
    const std::size_t sim = sim_free_.load();
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    const bool have = GlobalMemoryStatusEx(&ms) != 0;
    if (have) free_ram_.store(static_cast<std::size_t>(ms.ullAvailPhys));
    if (sim) {
        total = sim;
    } else {
        if (!have) return bytes_;
        const std::size_t reserve = opt_.reserve_bytes ? opt_.reserve_bytes
                                                       : std::max<std::size_t>(512u << 20, ms.ullTotalPhys / 10);
        // What we hold now, plus what is free beyond the reserve - or MINUS the
        // shortfall when other programs have pushed free RAM below the reserve.
        const long double t = static_cast<long double>(ram_in_use() + ext) + static_cast<long double>(ms.ullAvailPhys) -
                              static_cast<long double>(reserve);
        total = t > 0 ? static_cast<std::size_t>(t) : 0;
    }
    if (opt_.max_ram_bytes) total = std::min(total, opt_.max_ram_bytes);
    return total > ext ? total - ext : 0;
}

std::size_t Memory::stored_bytes() const {
    return pager_ ? static_cast<std::size_t>(pager_->store().stored_bytes.load()) : 0;
}

std::size_t Memory::min_ram_frames() const { return pager_ ? pager_->config().min_frames : 0; }

void Memory::enforce() {
    if (!pager_ || opt_.mode != MemMode::Auto) return;
    const std::size_t b = budget_.load();
    if (ram_in_use() <= b + (256u << 10)) return;
    const std::size_t want = frames_for(b);
    if (want < pager_->cap()) {
        pager_->set_cap(want);
        cap_changes_.fetch_add(1);
    }
}

// Only an explicit max_ram_bytes limit asks the program to free data. Free-RAM
// pressure from other programs is met by compression alone: a spike in some
// other program must never make the program throw its data away.
std::size_t Memory::shed_bytes() const {
    if (!pager_ || opt_.mode != MemMode::Auto || !opt_.max_ram_bytes) return 0;
    const std::size_t ext = external_.load();
    const std::size_t limit = opt_.max_ram_bytes > ext ? opt_.max_ram_bytes - ext : 0;
    // Charge the store for the RAM it holds, gaps included. Gaps are capped at
    // 1/8 of the data: dropping a key does not always free a whole span at
    // once, and waste that lingers must not make us drop key after key.
    const std::size_t data = stored_bytes();
    const std::size_t stored = std::min(pager_->store().held_bytes(), data + data / 8);
    const std::size_t floor = stored + min_ram_frames() * page_size();
    return floor > limit ? floor - limit : 0;
}

void Memory::prepare(std::size_t offset, std::size_t len) {
    if (!pager_ || len == 0) return;
    const std::size_t ps = page_size();
    const std::size_t first = offset / ps, last = (offset + len + ps - 1) / ps;
    pager_->prefault_range(first, last - first);
}

void Memory::discard(std::size_t offset, std::size_t len) {
    if (!pager_ || len == 0) return;
    const std::size_t ps = page_size();
    const std::size_t first = (offset + ps - 1) / ps, last = (offset + len) / ps;  // whole pages only
    if (last > first) pager_->discard(first, last - first);
}

std::size_t Memory::frames_for(std::size_t budget) const {
    const std::size_t stored = pager_->store().held_bytes();
    return budget > stored ? (budget - stored) / page_size() : 0;
}

void Memory::set_simulated_free(std::size_t bytes) {
    sim_free_ = bytes;
    if (wake_) SetEvent(wake_);  // react now, not at the next poll
}

// Memory-pressure monitor: turn free RAM into a frame cap. It wakes every
// 50 ms, and at once when told (set_simulated_free).
void Memory::monitor_loop() {
    const std::size_t pages = pager_->num_pages();
    while (!stop_.load()) {
        WaitForSingleObject(wake_, 50);
        if (stop_.load()) break;

        pager_->compact_store();  // first: gaps in the store use up the budget
        const std::size_t b = compute_budget();
        budget_ = b;
        std::size_t want = std::min(pages, frames_for(b));
        const std::size_t cur = pager_->cap();
        const std::size_t diff = want > cur ? want - cur : cur - want;
        // Ignore jitter: act on a change of more than 3% (or crossing "no pressure").
        if ((want >= pages) != (cur >= pages) || diff > std::max<std::size_t>(16, cur * 3 / 100)) {
            pager_->set_cap(want);
            cap_changes_.fetch_add(1);
        }
    }
}

MemoryReport Memory::report() const {
    MemoryReport r;
    const std::uint64_t n = samples_.load();
    r.avg_ram_bytes = n ? sum_ram_.load() / static_cast<double>(n) : static_cast<double>(ram_in_use());
    r.peak_ram_bytes = std::max(peak_ram_.load(), static_cast<double>(ram_in_use()));
    r.limit_bytes = ram_limit();
    if (pager_) {
        auto& s = pager_->stats();
        r.major_faults = s.major_faults;
        r.minor_faults = s.minor_faults;
        r.prefetched = s.prefetched;
        r.evictions = s.evictions;
        r.tune_grows = s.tune_grows;
        r.tune_shrinks = s.tune_shrinks;
        r.tune_rejects = s.tune_rejects;
        r.cap_changes = cap_changes_.load();
        r.engaged = s.evictions.load() > 0;
        r.compress_ms = static_cast<double>(pager_->store().compress_ns.load()) / 1e6;
        r.decompress_ms = static_cast<double>(pager_->store().decompress_ns.load()) / 1e6;
        r.fault_ms = static_cast<double>(s.major_fault_ns.load()) / 1e6;
        auto& c = sys::counters();
        r.syscalls = c.commit + c.decommit + c.protect;
    }
    return r;
}

}  // namespace pf
