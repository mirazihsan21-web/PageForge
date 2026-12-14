// Unit tests for the cache building blocks: RESP parser, arena, glob, keyspace.
#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "vm/store.hpp"
#include "cache/arena.hpp"
#include "cache/keyspace.hpp"
#include "cache/resp.hpp"
#include "doctest.h"

using namespace pf;

namespace {
std::vector<std::string> V(std::initializer_list<const char*> l) { return {l.begin(), l.end()}; }

std::string run(Keyspace& ks, std::vector<std::string> argv) {
    std::string out;
    ks.exec(argv, out);
    return out;
}
}  // namespace

TEST_CASE("RESP parser handles split packets, pipelines and inline commands") {
    resp::Parser p;
    std::vector<std::string> argv;
    std::string err;
    const std::string msg = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nva\r\nl\r\n*1\r\n$4\r\nPING\r\n";
    // feed one byte at a time: never a wrong parse, two commands in the end
    int got = 0;
    for (char ch : msg) {
        p.feed(&ch, 1);
        while (p.next(argv, err) == resp::Parser::Result::Ok) {
            ++got;
            if (got == 1) CHECK(argv == V({"SET", "key", "va\r\nl"}));
            if (got == 2) CHECK(argv == V({"PING"}));
        }
    }
    CHECK(got == 2);
    const std::string inl = "set a \"hello world\" 'x y'\r\n";
    p.feed(inl.data(), inl.size());
    REQUIRE(p.next(argv, err) == resp::Parser::Result::Ok);
    CHECK(argv == V({"set", "a", "hello world", "x y"}));
    const std::string bad = "*1\r\n$-5\r\n";
    p.feed(bad.data(), bad.size());
    CHECK(p.next(argv, err) == resp::Parser::Result::Error);
}

TEST_CASE("glob matching follows Redis rules") {
    auto m = [](const char* p, const char* s) { return Keyspace::glob_match(p, std::strlen(p), s, std::strlen(s)); };
    CHECK(m("*", "anything"));
    CHECK(m("user:*", "user:42"));
    CHECK_FALSE(m("user:*", "order:1"));
    CHECK(m("h?llo", "hello"));
    CHECK(m("h[ae]llo", "hallo"));
    CHECK_FALSE(m("h[^e]llo", "hello"));
    CHECK(m("h[a-c]llo", "hbllo"));
    CHECK(m("a\\*b", "a*b"));
    CHECK_FALSE(m("a\\*b", "axb"));
}

TEST_CASE("arena reuses freed blocks and gives large blocks' RAM back") {
    MemoryOptions mo;
    mo.bytes = 64u << 20;
    mo.prefault = false;
    mo.auto_tune = 0;
    Memory mem(mo);
    mem.register_this_thread();
    Arena a(mem);
    const auto x = a.alloc(100);
    std::memset(a.ptr(x), 7, 100);
    a.free(x, 100);
    CHECK(a.alloc(100) == x);  // same size class: recycled
    const std::size_t before = mem.pager()->committed();
    const auto big = a.alloc(1u << 20);
    std::memset(a.ptr(big), 1, 1u << 20);
    CHECK(mem.pager()->committed() >= before + 256);
    a.free(big, 1u << 20);
    CHECK(mem.pager()->committed() <= before + 1);  // discarded at once
    const auto big2 = a.alloc(1u << 20);
    CHECK(big2 == big);                 // best fit reuse
    CHECK(a.ptr(big2)[12345] == 0);     // discarded pages come back zeroed
    CHECK(Arena::block_size(100) == Arena::block_size(101));
}

TEST_CASE("keyspace: commands, LRU order and pressure shedding without a network") {
    CacheOptions co;
    co.capacity_bytes = 256u << 20;
    co.simulated_free_bytes = 512u << 20;
    co.max_memory_bytes = 8u << 20;  // the user's limit: only this may drop keys
    co.min_ram_bytes = 2u << 20;
    Keyspace ks(co);
    ks.attach_thread();
    CHECK(run(ks, {"SET", "a", "1"}) == "+OK\r\n");
    CHECK(run(ks, {"GET", "a"}) == "$1\r\n1\r\n");
    CHECK(run(ks, {"INCRBY", "a", "9"}) == ":10\r\n");
    CHECK(run(ks, {"GET", "nope"}) == "$-1\r\n");
    CHECK(run(ks, {"DEL", "a"}) == ":1\r\n");
    std::string out;
    CHECK_FALSE(ks.exec(V({"SHUTDOWN"}), out));

    // Fill 16 MB of incompressible values into an 8 MB limit: the keyspace
    // must drop LRU keys and the most recent ones must survive.
    std::string v(4000, 'x');
    unsigned s = 1;
    for (int i = 0; i < 4000; ++i) {
        for (char& c : v) {
            s = s * 1103515245u + 12345u;
            c = static_cast<char>(s >> 16);
        }
        run(ks, {"SET", "k" + std::to_string(i), v});
    }
    for (int t = 0; t < 200 && ks.memory().ram_in_use() > (9u << 20); ++t) {
        Sleep(20);
        ks.housekeeping();
    }
    CHECK(ks.memory().ram_in_use() <= (9u << 20));
    CHECK(ks.stats().evicted_keys > 0);
    CHECK(ks.keys() < 4000);
    CHECK(run(ks, {"EXISTS", "k3999"}) == ":1\r\n");
    CHECK(run(ks, {"GET", "k3999"}) == "$4000\r\n" + v + "\r\n");
}

TEST_CASE("arena churn: contents survive, free runs merge, address space does not creep") {
    MemoryOptions mo;
    mo.bytes = 256u << 20;
    mo.prefault = false;
    mo.auto_tune = 0;
    Memory mem(mo);
    mem.register_this_thread();
    Arena a(mem);
    struct Blk { std::uint64_t off; std::size_t n; unsigned char tag; };
    std::vector<Blk> live;
    std::uint64_t rng = 12345;
    auto rnd = [&] { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return static_cast<std::size_t>(rng >> 33); };
    std::size_t peak_hw = 0;
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 4000; ++i) {
            if (live.size() < 300 || rnd() % 2) {
                // mix of small values and large values from 1 to 40 pages
                const std::size_t n = rnd() % 3 ? 1 + rnd() % 3000 : 33000 + rnd() % (160 * 1024);
                const auto off = a.alloc(n);
                REQUIRE(off != Arena::kNone);
                const unsigned char tag = static_cast<unsigned char>(1 + rnd() % 250);
                std::memset(a.ptr(off), tag, n);
                live.push_back({off, n, tag});
            } else {
                const std::size_t k = rnd() % live.size();
                const Blk b = live[k];
                const auto* p = a.ptr(b.off);
                bool ok = p[0] == b.tag && p[b.n - 1] == b.tag && p[b.n / 2] == b.tag;
                CHECK(ok);
                a.free(b.off, b.n);
                live[k] = live.back();
                live.pop_back();
            }
        }
        peak_hw = std::max(peak_hw, a.high_water());
        // free everything: all large runs must merge back and give the top back
        for (auto& b : live) a.free(b.off, b.n);
        live.clear();
        CHECK(a.live_bytes() == 0);
        CHECK(a.large_free_runs() <= 2);  // only runs pinned below small-value chunks remain
    }
    // three rounds of the same churn must not need more address space than the first
    CHECK(a.high_water() <= peak_hw);
    CHECK(peak_hw < mo.bytes / 2);
}

TEST_CASE("keyspace churn under memory pressure matches a plain model") {
    CacheOptions co;
    co.capacity_bytes = 256u << 20;
    co.simulated_free_bytes = 6u << 20;  // squeezed: most values live compressed
    co.min_ram_bytes = 1u << 20;
    Keyspace ks(co);
    ks.attach_thread();
    std::unordered_map<std::string, std::string> model;
    std::uint64_t rng = 99;
    auto rnd = [&] { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return static_cast<std::size_t>(rng >> 33); };
    auto value = [&](std::size_t n) {
        std::string v;
        while (v.size() < n) v += "{\"k\":" + std::to_string(rnd() % 1000) + ",\"tag\":\"abc\"},";
        v.resize(n);
        return v;
    };
    for (int i = 0; i < 30000; ++i) {
        const std::string k = "k" + std::to_string(rnd() % 3000);
        const std::size_t op = rnd() % 100;
        if (op < 45) {
            const std::string v = value(rnd() % 4 ? 1 + rnd() % 2000 : 20000 + rnd() % 60000);
            run(ks, {"SET", k, v});
            model[k] = v;
        } else if (op < 60) {
            const std::string add = value(1 + rnd() % 900);
            run(ks, {"APPEND", k, add});
            model[k] += add;
        } else if (op < 70) {
            run(ks, {"DEL", k});
            model.erase(k);
        } else if (op < 75) {
            const std::string k2 = "k" + std::to_string(rnd() % 3000);
            const std::string r = run(ks, {"RENAME", k, k2});
            if (model.count(k)) {
                CHECK(r == "+OK\r\n");
                const std::string v = model[k];
                model.erase(k);
                model[k2] = v;
            } else {
                CHECK(r.rfind("-ERR", 0) == 0);
            }
        } else {
            const std::string r = run(ks, {"GET", k});
            auto it = model.find(k);
            if (it == model.end()) CHECK(r == "$-1\r\n");
            else {
                bool same = r == "$" + std::to_string(it->second.size()) + "\r\n" + it->second + "\r\n";
                CHECK(same);
            }
        }
        if (i % 500 == 0) ks.housekeeping();
    }
    CHECK(ks.keys() == model.size());
    CHECK(ks.stats().evicted_keys == 0);  // free-RAM pressure never drops keys
    CHECK(ks.memory().stored_bytes() > 0);  // it really was compressing
    std::size_t bad = 0;
    for (auto& kv : model)
        if (run(ks, {"GET", kv.first}) != "$" + std::to_string(kv.second.size()) + "\r\n" + kv.second + "\r\n") ++bad;
    CHECK(bad == 0);
}

namespace {
// A model of the keyspace with both types: a key holds a string or a hash.
struct Model {
    std::unordered_map<std::string, std::string> str;
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> hash;
    void del(const std::string& k) { str.erase(k); hash.erase(k); }
};
std::string bulk(const std::string& v) { return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n"; }
const std::string kWrongType = "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n";
}  // namespace

TEST_CASE("keyspace churn with hashes and strings under memory pressure matches a model") {
    CacheOptions co;
    co.capacity_bytes = 256u << 20;
    co.simulated_free_bytes = 6u << 20;  // squeezed: most field values live compressed
    co.min_ram_bytes = 1u << 20;
    Keyspace ks(co);
    ks.attach_thread();
    Model m;
    std::uint64_t rng = 7;
    auto rnd = [&] { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return static_cast<std::size_t>(rng >> 33); };
    auto value = [&](std::size_t n) {
        std::string v;
        while (v.size() < n) v += "{\"id\":" + std::to_string(rnd() % 1000) + ",\"name\":\"abc\"},";
        v.resize(n);
        return v;
    };
    std::size_t wrongtype_seen = 0;
    for (int i = 0; i < 40000; ++i) {
        const std::string k = "k" + std::to_string(rnd() % 1500);
        const std::string f = "f" + std::to_string(rnd() % 40);
        const std::size_t op = rnd() % 100;
        if (op < 10) {  // SET replaces a hash too
            const std::string v = value(1 + rnd() % 1500);
            CHECK(run(ks, {"SET", k, v}) == "+OK\r\n");
            m.del(k);
            m.str[k] = v;
        } else if (op < 45) {
            const std::string v = value(rnd() % 8 ? rnd() % 1200 : 5000 + rnd() % 30000);
            const std::string r = run(ks, {"HSET", k, f, v});
            if (m.str.count(k)) { CHECK(r == kWrongType); ++wrongtype_seen; }
            else {
                CHECK(r == (m.hash[k].count(f) ? ":0\r\n" : ":1\r\n"));
                m.hash[k][f] = v;
            }
        } else if (op < 52) {
            const std::string r = run(ks, {"HDEL", k, f});
            if (m.str.count(k)) CHECK(r == kWrongType);
            else {
                auto it = m.hash.find(k);
                const bool had = it != m.hash.end() && it->second.erase(f);
                CHECK(r == (had ? ":1\r\n" : ":0\r\n"));
                if (it != m.hash.end() && it->second.empty()) m.hash.erase(it);  // empty hash = no key
            }
        } else if (op < 56) {
            run(ks, {"DEL", k});
            m.del(k);
        } else if (op < 60) {
            const std::string k2 = "k" + std::to_string(rnd() % 1500);
            const std::string r = run(ks, {"RENAME", k, k2});
            if (m.str.count(k) || m.hash.count(k)) {
                CHECK(r == "+OK\r\n");
                if (k != k2) {
                    auto s = m.str.find(k);
                    auto h = m.hash.find(k);
                    std::string sv;
                    std::unordered_map<std::string, std::string> hv;
                    const bool is_str = s != m.str.end();
                    if (is_str) sv = s->second; else hv = h->second;
                    m.del(k);
                    m.del(k2);
                    if (is_str) m.str[k2] = sv; else m.hash[k2] = hv;
                }
            }
        } else if (op < 64) {
            const std::string r = run(ks, {"HINCRBY", k, "n", "3"});
            if (m.str.count(k)) CHECK(r == kWrongType);
            else {
                std::string& cur = m.hash[k]["n"];
                const long long v = (cur.empty() ? 0 : std::stoll(cur)) + 3;
                cur = std::to_string(v);
                CHECK(r == ":" + cur + "\r\n");
            }
        } else if (op < 70) {
            const std::string r = run(ks, {"GET", k});
            if (m.hash.count(k)) { CHECK(r == kWrongType); ++wrongtype_seen; }
            else if (m.str.count(k)) CHECK(r == bulk(m.str[k]));
            else CHECK(r == "$-1\r\n");
        } else {
            const std::string r = run(ks, {"HGET", k, f});
            if (m.str.count(k)) CHECK(r == kWrongType);
            else {
                auto h = m.hash.find(k);
                if (h == m.hash.end() || !h->second.count(f)) CHECK(r == "$-1\r\n");
                else {
                    const bool same = r == bulk(h->second[f]);
                    CHECK(same);
                }
            }
        }
        if (i % 500 == 0) ks.housekeeping();
    }
    CHECK(wrongtype_seen > 0);
    CHECK(ks.keys() == m.str.size() + m.hash.size());
    CHECK(ks.stats().evicted_keys == 0);  // free-RAM pressure never drops keys
    CHECK(ks.memory().stored_bytes() > 0);  // it really was compressing
    std::size_t bad = 0;
    for (auto& kv : m.hash) {
        if (run(ks, {"HLEN", kv.first}) != ":" + std::to_string(kv.second.size()) + "\r\n") ++bad;
        for (auto& fv : kv.second)
            if (run(ks, {"HGET", kv.first, fv.first}) != bulk(fv.second)) ++bad;
        if (run(ks, {"TYPE", kv.first}) != "+hash\r\n") ++bad;
    }
    for (auto& kv : m.str)
        if (run(ks, {"GET", kv.first}) != bulk(kv.second)) ++bad;
    CHECK(bad == 0);
    // Deleting everything gives the accounting back to zero.
    run(ks, {"FLUSHALL"});
    CHECK(ks.logical_bytes() == 0);
    CHECK(ks.index_bytes() == 0);
}

TEST_CASE("keyspace: hashes under a tight --maxmemory are evicted whole, never torn") {
    CacheOptions co;
    co.capacity_bytes = 256u << 20;
    co.max_memory_bytes = 16u << 20;
    Keyspace ks(co);
    ks.attach_thread();
    std::uint64_t rng = 11;
    auto rnd = [&] { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return static_cast<std::size_t>(rng >> 33); };
    auto noise = [&](std::size_t n) {  // incompressible
        std::string v(n, '\0');
        for (auto& c : v) c = static_cast<char>(rnd());
        return v;
    };
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> m;
    for (int h = 0; h < 600; ++h) {  // 600 hashes x 20 fields x 3 KB = 36 MB into 16 MB
        const std::string k = "h" + std::to_string(h);
        for (int f = 0; f < 20; ++f) {
            const std::string v = noise(3000);
            const std::string r = run(ks, {"HSET", k, "f" + std::to_string(f), v});
            CAPTURE(r);
            CHECK((r == ":1\r\n" || r.rfind("-OOM", 0) == 0));
            if (r == ":1\r\n") m[k]["f" + std::to_string(f)] = v;
        }
        if (h % 20 == 0) ks.housekeeping();
    }
    ks.housekeeping();
    CHECK(ks.stats().evicted_keys > 0);
    CHECK(ks.keys() < 600);
    std::size_t kept = 0, bad = 0;
    for (auto& kv : m) {
        const std::string len = run(ks, {"HLEN", kv.first});
        if (len == ":0\r\n") continue;  // evicted as a whole
        ++kept;
        // The hash being written is never evicted from under itself, so a
        // kept hash has every field it was given.
        if (len != ":" + std::to_string(kv.second.size()) + "\r\n") ++bad;
        for (auto& fv : kv.second)
            if (run(ks, {"HGET", kv.first, fv.first}) != bulk(fv.second)) ++bad;
    }
    CHECK(kept > 0);
    CHECK(bad == 0);
    CHECK(ks.memory().ram_in_use() + ks.index_bytes() < (20u << 20));
}

TEST_CASE("block pool: random churn keeps every block intact and gives RAM back") {
    BlockPool pool;
    struct B { std::uint8_t* p; std::size_t n; std::uint8_t tag; };
    std::vector<B> live;
    std::size_t bytes = 0;
    unsigned s = 7;
    auto rnd = [&] { s = s * 1664525u + 1013904223u; return s >> 8; };
    auto add = [&] {
        const std::size_t n = rnd() % 4 == 0 ? 4096 : 1 + rnd() % 4096;
        B b{static_cast<std::uint8_t*>(pool.alloc(n)), n, static_cast<std::uint8_t>(rnd())};
        std::memset(b.p, b.tag, n);
        live.push_back(b);
        bytes += n;
    };
    auto remove = [&](std::size_t i) {
        const B b = live[i];
        bool ok = true;
        for (std::size_t k = 0; k < b.n; ++k) ok = ok && b.p[k] == b.tag;
        CHECK(ok);  // overlapping blocks would have overwritten it
        pool.free(b.p, b.n);
        bytes -= b.n;
        live[i] = live.back();
        live.pop_back();
    };
    for (int i = 0; i < 5000; ++i) add();
    for (int i = 0; i < 20000; ++i) { remove(rnd() % live.size()); add(); }
    CHECK(pool.held_bytes() >= bytes);
    CHECK(pool.held_bytes() < bytes + bytes / 2);
    while (!live.empty()) remove(live.size() - 1);
    CHECK(pool.held_bytes() <= (1u << 20));  // only the small reuse reserve is left
}

TEST_CASE("block pool: compaction closes gaps and moves blocks intact") {
    BlockPool pool;
    struct B { std::uint8_t* p; std::size_t n; std::uint8_t tag; };
    std::vector<B> live;
    unsigned s = 3;
    auto rnd = [&] { s = s * 1664525u + 1013904223u; return s >> 8; };
    for (int i = 0; i < 20000; ++i) {
        const std::size_t n = 1 + rnd() % 4096;
        B b{static_cast<std::uint8_t*>(pool.alloc(n)), n, static_cast<std::uint8_t>(rnd())};
        std::memset(b.p, b.tag, n);
        live.push_back(b);
    }
    // Free 3 of 4 at random: nearly every span stays partly used.
    std::vector<B> keep;
    std::size_t bytes = 0;
    for (auto& b : live) {
        if (rnd() % 4) { pool.free(b.p, b.n); continue; }
        keep.push_back(b);
        bytes += b.n;
    }
    const std::size_t before = pool.held_bytes();
    CHECK(before > 2 * bytes);  // the problem
    CHECK(pool.begin_compact() > 0);
    for (auto& b : keep) b.p = static_cast<std::uint8_t*>(pool.relocate(b.p, b.n));
    pool.end_compact();
    CHECK(pool.held_bytes() < bytes + bytes / 3);  // the cure
    CHECK(pool.begin_compact() == 0);              // nothing left worth doing
    bool ok = true;
    for (auto& b : keep) for (std::size_t k = 0; k < b.n; ++k) ok = ok && b.p[k] == b.tag;
    CHECK(ok);
    // Not relocating must be safe too: closed spans reopen and stay usable.
    for (std::size_t i = 0; i < keep.size(); ++i) if (i % 4) pool.free(keep[i].p, keep[i].n);
    pool.begin_compact();
    pool.end_compact();
    for (std::size_t i = 0; i < keep.size(); i += 4) pool.free(keep[i].p, keep[i].n);
    CHECK(pool.held_bytes() <= (1u << 20));
}
