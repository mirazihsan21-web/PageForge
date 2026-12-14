// The classic bounded buffer (producer-consumer problem), built directly on
// Win32 kernel objects:
//   slots_free_ : counting semaphore = how many empty slots remain
//   slots_full_ : counting semaphore = how many items are waiting
//   cs_         : critical section (mutex) protecting head/tail
//
// Producer: wait(slots_free) -> lock -> put -> unlock -> signal(slots_full)
// Consumer: wait(slots_full) -> lock -> get -> unlock -> signal(slots_free)
//
// In PageForge the producer is the kswapd scanner (it picks victim pages) and
// the consumers are the compressor threads (they evict + compress them).
#pragma once
#include "common.hpp"
#include "vm/sys.hpp"

#include <atomic>
#include <stdexcept>
#include <vector>

namespace pf {

template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : buf_(capacity) {
        slots_free_ = CreateSemaphoreW(nullptr, static_cast<LONG>(capacity), static_cast<LONG>(capacity), nullptr);
        slots_full_ = CreateSemaphoreW(nullptr, 0, static_cast<LONG>(capacity), nullptr);
        if (!slots_free_ || !slots_full_) throw std::runtime_error("CreateSemaphore failed");
        InitializeCriticalSection(&cs_);
    }
    ~BoundedQueue() {
        DeleteCriticalSection(&cs_);
        CloseHandle(slots_free_);
        CloseHandle(slots_full_);
    }
    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    void push(const T& v) {
        // Try without blocking first so we can count how often the producer
        // had to wait because the buffer was full.
        if (WaitForSingleObject(slots_free_, 0) != WAIT_OBJECT_0) {
            producer_waits.fetch_add(1, std::memory_order_relaxed);
            sys::counters().sem_wait.fetch_add(1, std::memory_order_relaxed);
            WaitForSingleObject(slots_free_, INFINITE);
        }
        EnterCriticalSection(&cs_);
        buf_[tail_] = v;
        tail_ = (tail_ + 1) % buf_.size();
        ++count_;
        LeaveCriticalSection(&cs_);
        sys::counters().sem_release.fetch_add(1, std::memory_order_relaxed);
        ReleaseSemaphore(slots_full_, 1, nullptr);
        pushed.fetch_add(1, std::memory_order_relaxed);
    }

    T pop() {
        if (WaitForSingleObject(slots_full_, 0) != WAIT_OBJECT_0) {
            consumer_waits.fetch_add(1, std::memory_order_relaxed);
            sys::counters().sem_wait.fetch_add(1, std::memory_order_relaxed);
            WaitForSingleObject(slots_full_, INFINITE);
        }
        EnterCriticalSection(&cs_);
        T v = buf_[head_];
        head_ = (head_ + 1) % buf_.size();
        --count_;
        LeaveCriticalSection(&cs_);
        sys::counters().sem_release.fetch_add(1, std::memory_order_relaxed);
        ReleaseSemaphore(slots_free_, 1, nullptr);
        popped.fetch_add(1, std::memory_order_relaxed);
        return v;
    }

    std::size_t capacity() const { return buf_.size(); }
    std::size_t depth() {
        EnterCriticalSection(&cs_);
        std::size_t c = count_;
        LeaveCriticalSection(&cs_);
        return c;
    }

    std::atomic<std::uint64_t> pushed{0}, popped{0};
    std::atomic<std::uint64_t> producer_waits{0}, consumer_waits{0};

private:
    std::vector<T> buf_;
    std::size_t head_ = 0, tail_ = 0, count_ = 0;
    HANDLE slots_free_ = nullptr;
    HANDLE slots_full_ = nullptr;
    CRITICAL_SECTION cs_;
};

}  // namespace pf
