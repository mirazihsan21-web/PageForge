#include <atomic>
#include <thread>
#include <vector>

#include "doctest.h"
#include "vm/bounded_queue.hpp"

using namespace pf;

TEST_CASE("Bounded queue delivers every item exactly once (4 producers, 4 consumers)") {
    BoundedQueue<int> q(8);  // small capacity forces both sides to block
    constexpr int kProducers = 4, kConsumers = 4, kPer = 20000;
    std::vector<std::atomic<int>> seen(kProducers * kPer);
    for (auto& s : seen) s = 0;

    std::vector<std::thread> ts;
    for (int p = 0; p < kProducers; ++p)
        ts.emplace_back([&, p] {
            for (int i = 0; i < kPer; ++i) q.push(p * kPer + i);
        });
    for (int c = 0; c < kConsumers; ++c)
        ts.emplace_back([&] {
            for (;;) {
                int v = q.pop();
                if (v < 0) return;
                seen[static_cast<std::size_t>(v)].fetch_add(1);
            }
        });
    for (int p = 0; p < kProducers; ++p) ts[static_cast<std::size_t>(p)].join();
    for (int c = 0; c < kConsumers; ++c) q.push(-1);  // one stop marker per consumer
    for (int c = 0; c < kConsumers; ++c) ts[static_cast<std::size_t>(kProducers + c)].join();

    int dup = 0, missing = 0;
    for (auto& s : seen) {
        if (s == 0) ++missing;
        if (s > 1) ++dup;
    }
    CHECK(missing == 0);
    CHECK(dup == 0);
    CHECK(q.depth() == 0);
    CHECK(q.producer_waits.load() > 0);  // the buffer really did fill up
}
