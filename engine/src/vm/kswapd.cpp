// Background reclaim: a "kswapd" scanner thread plus a pool of compressor
// threads, connected by a bounded queue (producer-consumer).
//
// Without this, every fault that finds RAM full must evict a page itself
// ("direct reclaim"), which puts compression on the fault path. With it,
// free frames are kept above a low watermark ahead of time, so most faults
// find a free frame immediately.
#include <algorithm>
#include <cmath>

#include "vm/pager.hpp"

namespace pf {

void Pager::maybe_wake_kswapd_locked() {
    if (!background_running_) return;
    const double free_soon =
        static_cast<double>(limit_.load()) - static_cast<double>(committed_.load()) + static_cast<double>(evicting_);
    if (free_soon < std::max(1.0, cfg_.low_watermark * static_cast<double>(limit_.load()))) SetEvent(kswapd_wake_);
}

void Pager::start_background() {
    const std::size_t cap = std::max<std::size_t>(8, static_cast<std::size_t>(cfg_.compressor_threads) * 4);
    queue_ = std::make_unique<BoundedQueue<EvictJob>>(cap);
    kswapd_wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // auto-reset event
    stop_ = false;
    for (int i = 0; i < cfg_.compressor_threads; ++i) workers_.emplace_back([this] { compressor_loop(); });
    kswapd_ = std::thread([this] { kswapd_loop(); });
    background_running_ = true;
}

void Pager::stop_background() {
    if (!background_running_) return;
    stop_ = true;
    SetEvent(kswapd_wake_);
    if (kswapd_.joinable()) kswapd_.join();
    for (std::size_t i = 0; i < workers_.size(); ++i) queue_->push(EvictJob{0, PageState::Untouched, true});
    for (auto& t : workers_)
        if (t.joinable()) t.join();
    workers_.clear();
    background_running_ = false;
}

void Pager::kswapd_loop() {
    std::vector<EvictJob> batch;
    while (!stop_.load()) {
        WaitForSingleObject(kswapd_wake_, 2);  // also poll every 2 ms
        if (stop_.load()) break;
        const double frames = static_cast<double>(limit_.load());  // may change under auto_tune
        const double high = std::max(2.0, std::ceil(cfg_.high_watermark * frames));
        batch.clear();
        AcquireSRWLockExclusive(&lock_);
        // Pages already being evicted count as "free soon".
        while (frames - static_cast<double>(committed_.load()) + static_cast<double>(evicting_) < high) {
            std::int64_t v = policy_->pick_victim();
            if (v == kNoVictim) break;
            PageState prev = begin_evict_locked(static_cast<std::uint32_t>(v));
            batch.push_back(EvictJob{static_cast<std::uint32_t>(v), prev, false});
        }
        ReleaseSRWLockExclusive(&lock_);
        // Producer side: blocks when the queue is full (slots_free == 0).
        for (const auto& j : batch) queue_->push(j);
    }
}

void Pager::compressor_loop() {
    for (;;) {
        EvictJob j = queue_->pop();  // consumer side: blocks when the queue is empty
        if (j.stop) return;
        busy_workers_.fetch_add(1, std::memory_order_relaxed);
        evict_page(j.page, j.prev);
        stats_.async_evictions.fetch_add(1, std::memory_order_relaxed);
        busy_workers_.fetch_sub(1, std::memory_order_relaxed);
    }
}

std::size_t Pager::queue_depth() { return queue_ ? queue_->depth() : 0; }
std::size_t Pager::queue_capacity() const { return queue_ ? queue_->capacity() : 0; }
std::uint64_t Pager::queue_producer_waits() const { return queue_ ? queue_->producer_waits.load() : 0; }

}  // namespace pf
