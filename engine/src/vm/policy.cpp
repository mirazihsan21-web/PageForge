#include "vm/policy.hpp"

#include <algorithm>
#include <limits>
#include <queue>
#include <set>
#include <stdexcept>

namespace pf {

const char* policy_name(PolicyKind k) {
    switch (k) {
        case PolicyKind::FIFO: return "fifo";
        case PolicyKind::Clock: return "clock";
        case PolicyKind::Random: return "random";
    }
    return "?";
}

bool parse_policy(const std::string& s, PolicyKind& out) {
    if (s == "fifo") { out = PolicyKind::FIFO; return true; }
    if (s == "clock") { out = PolicyKind::Clock; return true; }
    if (s == "random") { out = PolicyKind::Random; return true; }
    return false;
}

namespace {

// FIFO: evict the page that has been resident the longest.
class FifoPolicy final : public Policy {
public:
    PolicyKind kind() const override { return PolicyKind::FIFO; }
    void on_insert(std::uint32_t p) override {
        order_.push_back(p);
        pos_[p] = std::prev(order_.end());
    }
    void on_remove(std::uint32_t p) override {
        auto it = pos_.find(p);
        if (it == pos_.end()) return;
        order_.erase(it->second);
        pos_.erase(it);
    }
    void on_reference(std::uint32_t) override {}  // FIFO ignores references
    std::int64_t pick_victim() override { return order_.empty() ? kNoVictim : order_.front(); }
    std::size_t size() const override { return order_.size(); }
    std::vector<std::int64_t> frames() const override { return {order_.begin(), order_.end()}; }

private:
    std::list<std::uint32_t> order_;
    std::unordered_map<std::uint32_t, std::list<std::uint32_t>::iterator> pos_;
};

// Clock (second chance): frames form a circle; a hand sweeps over them.
// Referenced pages get their bit cleared and a second chance; the first page
// found with bit 0 is the victim.
class ClockPolicy final : public Policy {
public:
    // `frames` can be huge (pf::Memory sizes it for the whole region), so the
    // circle is built as frames are first used. Slots past slots_.size() are
    // frames that have never held a page.
    explicit ClockPolicy(std::size_t frames) : frames_(frames) {}
    PolicyKind kind() const override { return PolicyKind::Clock; }

    void on_insert(std::uint32_t p) override {
        if (free_.empty()) {  // no freed frame to reuse: take the next unused one
            slots_.push_back(kEmpty);
            ref_.push_back(0);
            free_.push_back(slots_.size() - 1);
        }
        // Reuse the most recently freed slot: with synchronous eviction this is
        // exactly the victim's slot, matching the textbook algorithm.
        std::size_t s = free_.back();
        free_.pop_back();
        slots_[s] = p;
        ref_[s] = 1;
        if (p >= slot_of_.size()) slot_of_.resize(p + 1, kNoSlot);
        slot_of_[p] = static_cast<std::uint32_t>(s);
        ++count_;
    }
    void on_remove(std::uint32_t p) override {
        if (p >= slot_of_.size() || slot_of_[p] == kNoSlot) return;
        const std::size_t s = slot_of_[p];
        slots_[s] = kEmpty;
        ref_[s] = 0;
        free_.push_back(s);
        slot_of_[p] = kNoSlot;
        --count_;
    }
    void on_reference(std::uint32_t p) override {
        if (p < slot_of_.size() && slot_of_[p] != kNoSlot) ref_[slot_of_[p]] = 1;
    }
    std::int64_t pick_victim() override {
        if (count_ == 0) return kNoVictim;
        const std::size_t n = slots_.size();
        // At most two full sweeps: the first may clear every bit.
        for (std::size_t step = 0; step < 2 * n + 1; ++step) {
            if (hand_ >= n) hand_ = 0;  // skip the never-used frames
            const std::size_t s = hand_++;
            if (slots_[s] == kEmpty) continue;
            if (ref_[s]) {
                ref_[s] = 0;
                if (ref_cleared_) ref_cleared_(static_cast<std::uint32_t>(slots_[s]));
                continue;
            }
            return slots_[s];
        }
        return kNoVictim;
    }
    std::size_t size() const override { return count_; }
    std::int64_t hand() const override {
        return static_cast<std::int64_t>(hand_ % std::max<std::size_t>({frames_, slots_.size(), 1}));
    }
    std::vector<std::int64_t> frames() const override {
        std::vector<std::int64_t> f = slots_;
        if (f.size() < frames_) f.resize(frames_, kEmpty);
        return f;
    }

private:
    static constexpr std::int64_t kEmpty = -1;
    std::size_t frames_;
    std::vector<std::int64_t> slots_;
    std::vector<std::uint8_t> ref_;
    std::vector<std::size_t> free_;
    static constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;
    std::vector<std::uint32_t> slot_of_;  // page -> slot; 4 bytes per page, up to the highest page used
    std::size_t hand_ = 0;
    std::size_t count_ = 0;
};

// Random: evict any resident page (deterministic seed for reproducibility).
class RandomPolicy final : public Policy {
public:
    explicit RandomPolicy(std::uint32_t seed) : rng_(seed) {}
    PolicyKind kind() const override { return PolicyKind::Random; }
    void on_insert(std::uint32_t p) override {
        idx_[p] = pages_.size();
        pages_.push_back(p);
    }
    void on_remove(std::uint32_t p) override {
        auto it = idx_.find(p);
        if (it == idx_.end()) return;
        std::size_t i = it->second;
        std::uint32_t last = pages_.back();
        pages_[i] = last;
        idx_[last] = i;
        pages_.pop_back();
        idx_.erase(p);
    }
    void on_reference(std::uint32_t) override {}
    std::int64_t pick_victim() override {
        if (pages_.empty()) return kNoVictim;
        std::uniform_int_distribution<std::size_t> d(0, pages_.size() - 1);
        return pages_[d(rng_)];
    }
    std::size_t size() const override { return pages_.size(); }
    std::vector<std::int64_t> frames() const override { return {pages_.begin(), pages_.end()}; }

private:
    std::mt19937 rng_;
    std::vector<std::uint32_t> pages_;
    std::unordered_map<std::uint32_t, std::size_t> idx_;
};

}  // namespace

std::unique_ptr<Policy> make_policy(PolicyKind kind, std::size_t frames, std::uint32_t seed) {
    switch (kind) {
        case PolicyKind::FIFO: return std::make_unique<FifoPolicy>();
        case PolicyKind::Clock: return std::make_unique<ClockPolicy>(frames);
        case PolicyKind::Random: return std::make_unique<RandomPolicy>(seed);
    }
    throw std::invalid_argument("unknown policy");
}

SimResult simulate(PolicyKind kind, const std::vector<std::uint32_t>& refs, std::size_t frames,
                   std::uint32_t seed) {
    SimResult r;
    auto pol = make_policy(kind, frames, seed);
    std::unordered_map<std::uint32_t, bool> resident;
    for (std::uint32_t p : refs) {
        if (resident.count(p)) {
            ++r.hits;
            pol->on_reference(p);
            continue;
        }
        ++r.faults;
        if (pol->size() >= frames) {
            std::int64_t v = pol->pick_victim();
            pol->on_remove(static_cast<std::uint32_t>(v));
            resident.erase(static_cast<std::uint32_t>(v));
        }
        pol->on_insert(p);
        resident[p] = true;
    }
    return r;
}

SimResult simulate_opt(const std::vector<std::uint32_t>& refs, std::size_t frames) {
    SimResult r;
    const std::size_t n = refs.size();
    constexpr std::size_t kNever = std::numeric_limits<std::size_t>::max();
    // next_use[i] = index of the next reference to refs[i] after i.
    std::vector<std::size_t> next_use(n, kNever);
    std::unordered_map<std::uint32_t, std::size_t> last;
    for (std::size_t i = n; i-- > 0;) {
        auto it = last.find(refs[i]);
        next_use[i] = it == last.end() ? kNever : it->second;
        last[refs[i]] = i;
    }
    // Resident set ordered by next use (farthest first is the victim).
    std::set<std::pair<std::size_t, std::uint32_t>> by_next;
    std::unordered_map<std::uint32_t, std::size_t> cur_next;
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t p = refs[i];
        auto it = cur_next.find(p);
        if (it != cur_next.end()) {
            ++r.hits;
            by_next.erase({it->second, p});
        } else {
            ++r.faults;
            if (cur_next.size() >= frames) {
                auto victim = std::prev(by_next.end());
                cur_next.erase(victim->second);
                by_next.erase(victim);
            }
        }
        // Ties among "never used again" pages are broken by page number; any
        // choice is optimal.
        cur_next[p] = next_use[i];
        by_next.insert({next_use[i], p});
    }
    return r;
}

}  // namespace pf
