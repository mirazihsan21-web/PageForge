// Page replacement policies.
//
// These classes are pure logic: they only decide WHICH resident page to evict.
// The same code drives both the real pager (real page faults) and the offline
// simulator (a list of page numbers), so we can check that real-fault counts
// match the textbook.
#pragma once
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace pf {

enum class PolicyKind { FIFO, Clock, Random };

const char* policy_name(PolicyKind k);
bool parse_policy(const std::string& s, PolicyKind& out);

constexpr std::int64_t kNoVictim = -1;

class Policy {
public:
    // Called when Clock clears a page's reference bit. The real pager uses this
    // to revoke access (PAGE_NOACCESS) so the next touch causes a *minor* fault,
    // which is how we emulate a hardware reference bit in user space.
    using RefClearedHook = std::function<void(std::uint32_t page)>;

    virtual ~Policy() = default;
    virtual PolicyKind kind() const = 0;
    virtual void on_insert(std::uint32_t page) = 0;     // page became resident
    virtual void on_remove(std::uint32_t page) = 0;     // page left the resident set
    virtual void on_reference(std::uint32_t page) = 0;  // page was referenced (minor fault)
    virtual std::int64_t pick_victim() = 0;             // does NOT remove it
    virtual std::size_t size() const = 0;
    // Clock hand position as a frame slot index (-1 if not applicable).
    virtual std::int64_t hand() const { return -1; }
    // Resident pages in the policy's own order (FIFO queue order, Clock slots).
    virtual std::vector<std::int64_t> frames() const = 0;

    void set_ref_cleared_hook(RefClearedHook h) { ref_cleared_ = std::move(h); }

protected:
    RefClearedHook ref_cleared_;
};

// frames = number of physical frames (needed by Clock's circular slot array).
std::unique_ptr<Policy> make_policy(PolicyKind kind, std::size_t frames, std::uint32_t seed = 42);

// ---- Offline simulation ---------------------------------------------------

struct SimResult {
    std::uint64_t faults = 0;
    std::uint64_t hits = 0;
};

// Simulate a policy over a reference string of page numbers.
SimResult simulate(PolicyKind kind, const std::vector<std::uint32_t>& refs, std::size_t frames,
                   std::uint32_t seed = 42);

// Belady's optimal policy (OPT/MIN): evict the page used farthest in the future.
// Needs the whole future, so it only exists offline - it is the lower bound.
SimResult simulate_opt(const std::vector<std::uint32_t>& refs, std::size_t frames);

}  // namespace pf
