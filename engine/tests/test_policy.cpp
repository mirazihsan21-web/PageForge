#include "doctest.h"
#include "bench/bench.hpp"
#include "vm/policy.hpp"

using namespace pf;

static const std::vector<std::uint32_t> kBelady = {1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5};

TEST_CASE("Belady's anomaly: FIFO gives 9 faults with 3 frames and 10 with 4") {
    CHECK(simulate(PolicyKind::FIFO, kBelady, 3).faults == 9);
    CHECK(simulate(PolicyKind::FIFO, kBelady, 4).faults == 10);
}

TEST_CASE("OPT is optimal and has no anomaly on the Belady string") {
    CHECK(simulate_opt(kBelady, 3).faults == 7);
    CHECK(simulate_opt(kBelady, 4).faults == 6);
}

TEST_CASE("Classic textbook string (Silberschatz) with 3 frames") {
    const std::vector<std::uint32_t> refs = {7, 0, 1, 2, 0, 3, 0, 4, 2, 3, 0, 3, 2, 1, 2, 0, 1, 7, 0, 1};
    CHECK(simulate(PolicyKind::FIFO, refs, 3).faults == 15);
    CHECK(simulate_opt(refs, 3).faults == 9);
}

TEST_CASE("Clock gives a second chance to referenced pages") {
    auto c = make_policy(PolicyKind::Clock, 3);
    c->on_insert(1);
    c->on_insert(2);
    c->on_insert(3);
    // All reference bits are set on insert: the first sweep clears them all
    // and the hand comes back to page 1.
    CHECK(c->pick_victim() == 1);
    c->on_remove(1);
    c->on_insert(4);         // reuses page 1's slot
    c->on_reference(2);      // 2 is used again -> survives the next sweep
    CHECK(c->pick_victim() == 3);
}

TEST_CASE("Clock reports cleared reference bits through the hook") {
    auto c = make_policy(PolicyKind::Clock, 2);
    std::vector<std::uint32_t> cleared;
    c->set_ref_cleared_hook([&](std::uint32_t p) { cleared.push_back(p); });
    c->on_insert(10);
    c->on_insert(11);
    c->pick_victim();
    CHECK(cleared.size() == 2);
}

TEST_CASE("FIFO and Random remove pages correctly") {
    for (PolicyKind k : {PolicyKind::FIFO, PolicyKind::Random}) {
        auto p = make_policy(k, 4);
        for (std::uint32_t i = 0; i < 4; ++i) p->on_insert(i);
        CHECK(p->size() == 4);
        auto v = p->pick_victim();
        CHECK(v >= 0);
        p->on_remove(static_cast<std::uint32_t>(v));
        CHECK(p->size() == 3);
    }
}

TEST_CASE("OPT never does worse than FIFO, Clock or Random") {
    std::vector<std::uint32_t> refs;
    std::uint32_t x = 12345;
    for (int i = 0; i < 5000; ++i) {
        x = x * 1103515245u + 12345u;
        refs.push_back((x >> 16) % 50);
    }
    for (std::size_t f : {4u, 10u, 25u}) {
        auto opt = simulate_opt(refs, f).faults;
        CHECK(opt <= simulate(PolicyKind::FIFO, refs, f).faults);
        CHECK(opt <= simulate(PolicyKind::Clock, refs, f).faults);
        CHECK(opt <= simulate(PolicyKind::Random, refs, f).faults);
    }
}

TEST_CASE("Advisor finds the smallest budget near the best runtime and the cliff") {
    std::vector<GridPoint> g = {
        {PolicyKind::FIFO, 128, 900, 0},  {PolicyKind::Clock, 128, 800, 0},
        {PolicyKind::FIFO, 256, 300, 0},  {PolicyKind::Clock, 256, 200, 0},
        {PolicyKind::FIFO, 512, 150, 0},  {PolicyKind::Clock, 512, 105, 0},
        {PolicyKind::FIFO, 1024, 101, 0}, {PolicyKind::Clock, 1024, 100, 0},
    };
    Advice a = advise(g, "test");
    CHECK(a.ok);
    CHECK(a.recommended_frames == 512);
    CHECK(a.best == PolicyKind::Clock);
    CHECK(a.cliff_frames == 128);
    CHECK(a.cliff_to_frames == 256);
    CHECK(a.cliff_factor == doctest::Approx(4.0));
    CHECK(a.ram_saving == doctest::Approx(0.5));
    CHECK(a.fifo_ratio == doctest::Approx(150.0 / 105.0));
}

TEST_CASE("Working set of a loop over k pages is k") {
    std::vector<std::uint32_t> refs;
    for (int i = 0; i < 1000; ++i) refs.push_back(static_cast<std::uint32_t>(i % 10));
    CHECK(working_set_size(refs, 100) == doctest::Approx(10.0));
}
