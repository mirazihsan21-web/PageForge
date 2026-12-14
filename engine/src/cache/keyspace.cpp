#include "cache/keyspace.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "cache/resp.hpp"
#include "telemetry/telemetry.hpp"

namespace pf {

namespace {

// Per key, besides its text: map node + LRU node + bucket + heap headers.
// Measured: process memory grows by about this much per key.
constexpr std::size_t kKeyOverhead = 140;
// Per hash field, besides its name: its node in the hash's own table.
constexpr std::size_t kFieldOverhead = 80;

std::string upper(const std::string& s) {
    std::string r = s;
    for (char& c : r) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return r;
}

bool parse_ll(const std::string& s, long long& v) {
    if (s.empty() || s.size() > 20) return false;
    char* end = nullptr;
    errno = 0;
    v = std::strtoll(s.c_str(), &end, 10);
    return *end == '\0' && errno == 0;
}

std::string human(double b) {
    const char* u[] = {"B", "K", "M", "G", "T"};
    int i = 0;
    while (b >= 1024 && i < 4) { b /= 1024; ++i; }
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f%s", b, u[i]);
    return buf;
}

void wrong_args(std::string& out, const std::string& cmd) {
    std::string lc = cmd;
    for (char& c : lc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    resp::error(out, "ERR wrong number of arguments for '" + lc + "' command");
}

const char* kNotInt = "ERR value is not an integer or out of range";
const char* kOom = "OOM command not allowed when used memory > 'maxmemory'.";

}  // namespace

std::int64_t Keyspace::now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

Keyspace::Keyspace(const CacheOptions& opt) : opt_(opt) {
    MemoryOptions mo;
    mo.mode = MemMode::Auto;
    mo.bytes = opt.capacity_bytes;
    mo.max_ram_bytes = opt.max_memory_bytes;
    mo.reserve_bytes = opt.reserve_bytes;
    mo.min_ram_bytes = opt.min_ram_bytes ? opt.min_ram_bytes : 8u << 20;
    if (!opt.min_ram_bytes && opt.max_memory_bytes) mo.min_ram_bytes = std::min(mo.min_ram_bytes, opt.max_memory_bytes / 10);
    mo.simulated_free_bytes = opt.simulated_free_bytes;
    mo.compress = opt.compress;
    mo.prefault = false;  // a cache grows: commit pages as the arena hands them out
    // A cache wants all the RAM it is allowed, not the least it can survive
    // on, so the self-tuner (which trades speed for RAM) stays off.
    mo.auto_tune = 0;
    mem_ = std::make_unique<Memory>(mo);
    arena_ = std::make_unique<Arena>(*mem_);
    start_ms_ = now_ms();
}

Keyspace::~Keyspace() {
    arena_.reset();
    mem_.reset();
}

void Keyspace::attach_thread() { mem_->register_this_thread(); }

// ---------------------------------------------------------------- core

Keyspace::Entry* Keyspace::find(const std::string& key, bool touch) {
    auto it = map_.find(key);
    if (it == map_.end()) return nullptr;
    Entry& e = it->second;
    if (e.expire_ms && e.expire_ms <= now_ms()) {
        erase(it);
        ++stats_.expired_keys;
        return nullptr;
    }
    if (touch) lru_.splice(lru_.begin(), lru_, e.lru);
    return &e;
}

void Keyspace::erase(Map::iterator it) {
    Entry& e = it->second;
    if (e.hash) hash_free(*e.hash);
    if (e.off != Arena::kNone) arena_->free(e.off, e.len);
    value_bytes_ -= e.len;
    index_bytes_ -= it->first.size() + kKeyOverhead;
    if (e.expire_ms) ttl_.erase({e.expire_ms, it->first});
    lru_.erase(e.lru);
    map_.erase(it);
    ++dirty_;
}

bool Keyspace::evict_one() {
    if (lru_.empty()) return false;
    auto victim = std::prev(lru_.end());
    if (*victim == pinned_) {  // never the key a command is changing right now
        if (victim == lru_.begin()) return false;
        --victim;
    }
    auto it = map_.find(**victim);
    erase(it);
    ++stats_.evicted_keys;
    return true;
}

bool Keyspace::alloc_value(std::size_t n, std::uint64_t& off) {
    for (;;) {
        off = arena_->alloc(n);
        if (off != Arena::kNone) return true;
        if (!evict_one()) return false;  // even an empty cache cannot hold it
    }
}

void Keyspace::set_expire(Map::iterator it, std::int64_t at) {
    Entry& e = it->second;
    if (e.expire_ms) ttl_.erase({e.expire_ms, it->first});
    if (e.expire_ms != at) ++dirty_;
    e.expire_ms = at;
    if (at) ttl_.insert({at, it->first});
}

bool Keyspace::store_bytes(const char* data, std::size_t n, std::uint64_t& off) {
    off = Arena::kNone;
    if (n == 0) return true;
    // Over budget: the write pays for itself by dropping LRU keys first.
    if (mem_->must_shed()) {
        const std::size_t live0 = arena_->live_bytes();
        const std::size_t want = std::max<std::size_t>(2 * n, 4096);
        while (!lru_.empty() && live0 - arena_->live_bytes() < want && evict_one()) {}
    }
    if (!alloc_value(n, off)) return false;
    std::memcpy(arena_->ptr(off), data, n);
    mem_->enforce();
    return true;
}

std::string Keyspace::read(const Entry& e) const {
    if (e.hash || e.off == Arena::kNone || e.len == 0) return {};
    return std::string(reinterpret_cast<const char*>(arena_->ptr(e.off)), e.len);
}

bool Keyspace::set_value(const std::string& key, const char* data, std::size_t n, std::int64_t expire_ms,
                         bool keep_ttl) {
    auto it = map_.find(key);
    if (it != map_.end() && it->second.expire_ms && it->second.expire_ms <= now_ms()) {
        erase(it);
        ++stats_.expired_keys;
        it = map_.end();
    }
    if (it != map_.end()) {
        Entry& e = it->second;
        if (keep_ttl) expire_ms = e.expire_ms;
        // Same block size: overwrite in place, no allocation.
        if (e.off != Arena::kNone && n > 0 && Arena::block_size(e.len) == Arena::block_size(n)) {
            std::memcpy(arena_->ptr(e.off), data, n);
            ++dirty_;
            value_bytes_ = value_bytes_ - e.len + n;
            e.len = static_cast<std::uint32_t>(n);
            lru_.splice(lru_.begin(), lru_, e.lru);
            set_expire(it, expire_ms);
            mem_->enforce();  // the new bytes may compress worse than the old ones
            return true;
        }
        erase(it);
    }
    // Over budget: the write pays for itself by dropping LRU keys first
    // (like Redis' maxmemory), so a fast writer cannot outrun the shedding.
    if (mem_->must_shed()) {
        const std::size_t live0 = arena_->live_bytes();
        const std::size_t want = std::max<std::size_t>(2 * n, 4096);
        while (!lru_.empty() && live0 - arena_->live_bytes() < want) evict_one();
    }
    std::uint64_t off = Arena::kNone;
    if (n > 0 && !alloc_value(n, off)) {
        ++stats_.oom_rejects;
        return false;
    }
    if (n > 0) std::memcpy(arena_->ptr(off), data, n);
    mem_->enforce();
    auto ins = map_.emplace(key, Entry{}).first;
    Entry& e = ins->second;
    e.off = off;
    e.len = static_cast<std::uint32_t>(n);
    lru_.push_front(&ins->first);
    e.lru = lru_.begin();
    index_bytes_ += key.size() + kKeyOverhead;
    value_bytes_ += n;
    ++dirty_;
    if (expire_ms) set_expire(ins, expire_ms);
    return true;
}

void Keyspace::flush() {
    if (!map_.empty()) ++dirty_;
    map_.clear();
    lru_.clear();
    ttl_.clear();
    index_bytes_ = value_bytes_ = 0;
    // Give every page back to Windows at once and start a fresh arena.
    if (arena_->high_water()) mem_->discard(0, arena_->high_water());
    arena_ = std::make_unique<Arena>(*mem_);
}

void Keyspace::housekeeping() {
    const std::int64_t now = now_ms();
    // Active expiry: keys nobody reads again must still go away.
    int n = 0;
    while (!ttl_.empty() && ttl_.begin()->first <= now && n < 2000) {
        auto it = map_.find(ttl_.begin()->second);
        erase(it);
        ++stats_.expired_keys;
        ++n;
    }
    mem_->set_external_bytes(index_bytes_);
    // Periodic snapshot. After a failure, try again in 10 s rather than at
    // every tick.
    if (!opt_.snapshot_path.empty() && opt_.save_every_s > 0 && dirty_ > 0 &&
        now - last_save_ms_ >= opt_.save_every_s * 1000LL && now - last_save_try_ms_ >= 10000) {
        std::string msg;
        save_snapshot(msg);
        std::fprintf(stderr, "pfcache: %s\n", msg.c_str());
        std::fflush(stderr);
    }
    // Last resort: compression is not enough, drop least-recently-used keys.
    // A slice at a time - freed pages shrink only after PageForge re-evicts them.
    // Dropping keys loses data, so it waits until the shortage has lasted
    // 100 ms: the monitor thread first gets two chances to close gaps between
    // compressed pages, which may be all that is needed.
    const std::size_t over = mem_->shed_bytes();
    if (!over) over_since_ms_ = 0;
    else if (!over_since_ms_) over_since_ms_ = now;
    if (over && now - over_since_ms_ >= 100 && now - last_shed_ms_ >= 50 && !map_.empty()) {
        last_shed_ms_ = now;
        const std::size_t target = std::max<std::size_t>(64 * 1024, over);
        const std::size_t live0 = arena_->live_bytes();
        while (!map_.empty() && live0 - arena_->live_bytes() < target) evict_one();
    }
}

// ---------------------------------------------------------------- glob

bool Keyspace::glob_match(const char* p, std::size_t plen, const char* s, std::size_t slen, bool nocase) {
    auto eq = [nocase](char a, char b) {
        return nocase ? std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b))
                      : a == b;
    };
    while (plen && slen) {
        switch (*p) {
            case '*':
                while (plen > 1 && p[1] == '*') { ++p; --plen; }
                if (plen == 1) return true;
                for (std::size_t i = 0; i <= slen; ++i)
                    if (glob_match(p + 1, plen - 1, s + i, slen - i, nocase)) return true;
                return false;
            case '?':
                break;
            case '[': {
                ++p; --plen;
                const bool neg = plen && *p == '^';
                if (neg) { ++p; --plen; }
                bool match = false;
                while (plen && *p != ']') {
                    if (*p == '\\' && plen >= 2) {
                        ++p; --plen;
                        if (eq(*p, *s)) match = true;
                    } else if (plen >= 3 && p[1] == '-') {
                        char a = p[0], b = p[2];
                        if (a > b) std::swap(a, b);
                        if (*s >= a && *s <= b) match = true;
                        p += 2; plen -= 2;
                    } else if (eq(*p, *s)) {
                        match = true;
                    }
                    ++p; --plen;
                }
                if (neg) match = !match;
                if (!match) return false;
                if (!plen) return false;  // unterminated [
                break;
            }
            case '\\':
                if (plen >= 2) { ++p; --plen; }
                [[fallthrough]];
            default:
                if (!eq(*p, *s)) return false;
        }
        ++p; --plen;
        ++s; --slen;
    }
    while (plen && *p == '*') { ++p; --plen; }
    return plen == 0 && slen == 0;
}

// ---------------------------------------------------------------- commands

void Keyspace::cmd_set(const std::vector<std::string>& a, std::string& out) {
    // SET key value [NX|XX] [GET] [EX s|PX ms|EXAT s|PXAT ms|KEEPTTL]
    bool nx = false, xx = false, get = false, keep = false;
    std::int64_t expire = 0;
    for (std::size_t i = 3; i < a.size(); ++i) {
        const std::string o = upper(a[i]);
        if (o == "NX") nx = true;
        else if (o == "XX") xx = true;
        else if (o == "GET") get = true;
        else if (o == "KEEPTTL") keep = true;
        else if ((o == "EX" || o == "PX" || o == "EXAT" || o == "PXAT") && i + 1 < a.size() && !expire) {
            long long v = 0;
            if (!parse_ll(a[++i], v)) { resp::error(out, kNotInt); return; }
            if (v <= 0) { resp::error(out, "ERR invalid expire time in 'set' command"); return; }
            if (o == "EX") expire = now_ms() + v * 1000;
            else if (o == "PX") expire = now_ms() + v;
            else if (o == "EXAT") expire = v * 1000;
            else expire = v;
        } else {
            resp::error(out, "ERR syntax error");
            return;
        }
    }
    if ((nx && xx) || (keep && expire)) { resp::error(out, "ERR syntax error"); return; }
    Entry* e = find(a[1], false);
    std::string old;
    const bool existed = e != nullptr;
    if (get && wrong_type(e, out)) return;
    if (get && e) old = read(*e);
    if ((nx && existed) || (xx && !existed)) {
        if (get) existed ? resp::bulk(out, old) : resp::null_bulk(out);
        else resp::null_bulk(out);
        return;
    }
    if (!set_value(a[1], a[2].data(), a[2].size(), expire, keep)) {
        resp::error(out, "OOM command not allowed when used memory > 'maxmemory'.");
        return;
    }
    if (get) existed ? resp::bulk(out, old) : resp::null_bulk(out);
    else resp::simple(out, "OK");
}

void Keyspace::cmd_incr(const std::string& key, long long by, std::string& out) {
    long long v = 0;
    Entry* e = find(key);
    if (wrong_type(e, out)) return;
    if (e) {
        const std::string s = read(*e);
        if (!parse_ll(s, v)) { resp::error(out, kNotInt); return; }
    }
    if ((by > 0 && v > LLONG_MAX - by) || (by < 0 && v < LLONG_MIN - by)) {
        resp::error(out, "ERR increment or decrement would overflow");
        return;
    }
    v += by;
    const std::string s = std::to_string(v);
    if (!set_value(key, s.data(), s.size(), 0, true)) {
        resp::error(out, "OOM command not allowed when used memory > 'maxmemory'.");
        return;
    }
    resp::integer(out, v);
}

void Keyspace::cmd_expire(const std::vector<std::string>& a, std::string& out, bool ms, bool at) {
    long long v = 0;
    if (!parse_ll(a[2], v)) { resp::error(out, kNotInt); return; }
    auto it = map_.find(a[1]);
    if (it == map_.end() || !find(a[1], false)) { resp::integer(out, 0); return; }
    it = map_.find(a[1]);
    std::int64_t when = at ? (ms ? v : v * 1000) : now_ms() + (ms ? v : v * 1000);
    if (when <= now_ms()) {
        erase(it);
        ++stats_.expired_keys;
    } else {
        set_expire(it, when);
    }
    resp::integer(out, 1);
}

void Keyspace::cmd_ttl(const std::string& key, std::string& out, bool ms) {
    Entry* e = find(key, false);
    if (!e) { resp::integer(out, -2); return; }
    if (!e->expire_ms) { resp::integer(out, -1); return; }
    const std::int64_t left = e->expire_ms - now_ms();
    resp::integer(out, ms ? left : (left + 500) / 1000);
}

void Keyspace::cmd_scan(const std::vector<std::string>& a, std::string& out) {
    // SCAN cursor [MATCH pattern] [COUNT n]. The cursor is a position in the
    // table; keys added or removed during a scan may be missed or repeated.
    long long cur = 0, count = 10;
    std::string pat;
    if (!parse_ll(a[1], cur) || cur < 0) { resp::error(out, "ERR invalid cursor"); return; }
    for (std::size_t i = 2; i + 1 < a.size(); i += 2) {
        const std::string o = upper(a[i]);
        if (o == "MATCH") pat = a[i + 1];
        else if (o == "COUNT") {
            if (!parse_ll(a[i + 1], count) || count < 1) { resp::error(out, "ERR syntax error"); return; }
        } else { resp::error(out, "ERR syntax error"); return; }
    }
    if (a.size() % 2 == 1 && a.size() > 2) { resp::error(out, "ERR syntax error"); return; }
    std::vector<const std::string*> found;
    auto it = map_.begin();
    long long pos = 0;
    while (pos < cur && it != map_.end()) { ++it; ++pos; }
    const std::int64_t now = now_ms();
    long long seen = 0;
    for (; it != map_.end() && seen < count; ++it, ++pos, ++seen) {
        if (it->second.expire_ms && it->second.expire_ms <= now) continue;
        if (pat.empty() || glob_match(pat.data(), pat.size(), it->first.data(), it->first.size()))
            found.push_back(&it->first);
    }
    resp::array(out, 2);
    resp::bulk(out, it == map_.end() ? std::string("0") : std::to_string(pos));
    resp::array(out, found.size());
    for (auto* k : found) resp::bulk(out, *k);
}

void Keyspace::cmd_config(const std::vector<std::string>& a, std::string& out) {
    const std::string sub = upper(a[1]);
    if (sub == "GET" && a.size() == 3) {
        const std::vector<std::pair<std::string, std::string>> kv = {
            {"maxmemory", std::to_string(opt_.max_memory_bytes)},
            {"maxmemory-policy", "allkeys-lru"},
            {"save", ""},
            {"appendonly", "no"},
            {"databases", "1"},
            {"pageforge", "auto"},
        };
        std::vector<const std::pair<std::string, std::string>*> m;
        for (auto& p : kv)
            if (glob_match(a[2].data(), a[2].size(), p.first.data(), p.first.size(), true)) m.push_back(&p);
        resp::map(out, m.size());
        for (auto* p : m) {
            resp::bulk(out, p->first);
            resp::bulk(out, p->second);
        }
        return;
    }
    if (sub == "RESETSTAT") {
        stats_ = CacheStats{};
        resp::simple(out, "OK");
        return;
    }
    resp::error(out, "ERR CONFIG " + sub + " is not supported (settings are command-line options)");
}

bool Keyspace::exec(const std::vector<std::string>& a, std::string& out) {
    ++stats_.commands;
    const std::string cmd = upper(a[0]);
    const std::size_t n = a.size();
    auto arity = [&](std::size_t lo, std::size_t hi = 0) {
        if (n < lo || (hi && n > hi)) { wrong_args(out, cmd); return false; }
        return true;
    };

    if (cmd == "GET") {
        if (!arity(2, 2)) return true;
        Entry* e = find(a[1]);
        if (!e) { ++stats_.misses; resp::null_bulk(out); return true; }
        if (wrong_type(e, out)) return true;
        ++stats_.hits;
        if (e->off == Arena::kNone) resp::bulk(out, "", 0);
        else resp::bulk(out, arena_->ptr(e->off), e->len);
    } else if (cmd == "SET") {
        if (!arity(3)) return true;
        cmd_set(a, out);
    } else if (cmd == "MGET") {
        if (!arity(2)) return true;
        resp::array(out, n - 1);
        for (std::size_t i = 1; i < n; ++i) {
            Entry* e = find(a[i]);
            if (!e || e->hash) { ++stats_.misses; resp::null_bulk(out); continue; }  // Redis: nil for a hash
            ++stats_.hits;
            resp::bulk(out, read(*e));
        }
    } else if (cmd == "MSET") {
        if (n < 3 || n % 2 == 0) { wrong_args(out, cmd); return true; }
        for (std::size_t i = 1; i + 1 < n; i += 2)
            if (!set_value(a[i], a[i + 1].data(), a[i + 1].size(), 0, false)) {
                resp::error(out, "OOM command not allowed when used memory > 'maxmemory'.");
                return true;
            }
        resp::simple(out, "OK");
    } else if (cmd == "DEL" || cmd == "UNLINK") {
        if (!arity(2)) return true;
        long long c = 0;
        for (std::size_t i = 1; i < n; ++i)
            if (find(a[i], false)) {
                erase(map_.find(a[i]));
                ++c;
            }
        resp::integer(out, c);
    } else if (cmd == "EXISTS") {
        if (!arity(2)) return true;
        long long c = 0;
        for (std::size_t i = 1; i < n; ++i) c += find(a[i], false) ? 1 : 0;
        resp::integer(out, c);
    } else if (cmd == "SETNX") {
        if (!arity(3, 3)) return true;
        if (find(a[1], false)) { resp::integer(out, 0); return true; }
        if (!set_value(a[1], a[2].data(), a[2].size(), 0, false)) resp::error(out, "OOM command not allowed when used memory > 'maxmemory'.");
        else resp::integer(out, 1);
    } else if (cmd == "SETEX" || cmd == "PSETEX") {
        if (!arity(4, 4)) return true;
        long long v = 0;
        if (!parse_ll(a[2], v)) { resp::error(out, kNotInt); return true; }
        if (v <= 0) { resp::error(out, "ERR invalid expire time in '" + a[0] + "' command"); return true; }
        const std::int64_t at = now_ms() + (cmd == "SETEX" ? v * 1000 : v);
        if (!set_value(a[1], a[3].data(), a[3].size(), at, false)) resp::error(out, "OOM command not allowed when used memory > 'maxmemory'.");
        else resp::simple(out, "OK");
    } else if (cmd == "GETSET") {
        if (!arity(3, 3)) return true;
        Entry* e = find(a[1], false);
        if (wrong_type(e, out)) return true;
        const bool had = e != nullptr;
        const std::string old = had ? read(*e) : std::string();
        if (!set_value(a[1], a[2].data(), a[2].size(), 0, false)) { resp::error(out, "OOM command not allowed when used memory > 'maxmemory'."); return true; }
        had ? resp::bulk(out, old) : resp::null_bulk(out);
    } else if (cmd == "GETDEL") {
        if (!arity(2, 2)) return true;
        Entry* e = find(a[1], false);
        if (!e) { resp::null_bulk(out); return true; }
        if (wrong_type(e, out)) return true;
        resp::bulk(out, read(*e));
        erase(map_.find(a[1]));
    } else if (cmd == "INCR" || cmd == "DECR") {
        if (!arity(2, 2)) return true;
        cmd_incr(a[1], cmd == "INCR" ? 1 : -1, out);
    } else if (cmd == "INCRBY" || cmd == "DECRBY") {
        if (!arity(3, 3)) return true;
        long long by = 0;
        if (!parse_ll(a[2], by) || (cmd == "DECRBY" && by == LLONG_MIN)) { resp::error(out, kNotInt); return true; }
        cmd_incr(a[1], cmd == "INCRBY" ? by : -by, out);
    } else if (cmd == "APPEND") {
        if (!arity(3, 3)) return true;
        Entry* e = find(a[1]);
        if (wrong_type(e, out)) return true;
        std::string v = e ? read(*e) : std::string();
        v += a[2];
        if (!set_value(a[1], v.data(), v.size(), 0, true)) { resp::error(out, "OOM command not allowed when used memory > 'maxmemory'."); return true; }
        resp::integer(out, static_cast<long long>(v.size()));
    } else if (cmd == "STRLEN") {
        if (!arity(2, 2)) return true;
        Entry* e = find(a[1], false);
        if (wrong_type(e, out)) return true;
        resp::integer(out, e ? e->len : 0);
    } else if (cmd == "GETRANGE") {
        if (!arity(4, 4)) return true;
        long long s = 0, t = 0;
        if (!parse_ll(a[2], s) || !parse_ll(a[3], t)) { resp::error(out, kNotInt); return true; }
        Entry* e = find(a[1]);
        if (wrong_type(e, out)) return true;
        const long long len = e ? e->len : 0;
        if (s < 0) s = std::max(0LL, len + s);
        if (t < 0) t = len + t;
        t = std::min(t, len - 1);
        if (!e || len == 0 || s > t) { resp::bulk(out, "", 0); return true; }
        resp::bulk(out, arena_->ptr(e->off) + s, static_cast<std::size_t>(t - s + 1));
    } else if (cmd == "EXPIRE" || cmd == "PEXPIRE" || cmd == "EXPIREAT" || cmd == "PEXPIREAT") {
        if (!arity(3, 3)) return true;
        cmd_expire(a, out, cmd[0] == 'P', cmd.size() > 7 && cmd.compare(cmd.size() - 2, 2, "AT") == 0);
    } else if (cmd == "TTL" || cmd == "PTTL") {
        if (!arity(2, 2)) return true;
        cmd_ttl(a[1], out, cmd == "PTTL");
    } else if (cmd == "PERSIST") {
        if (!arity(2, 2)) return true;
        Entry* e = find(a[1], false);
        if (!e || !e->expire_ms) { resp::integer(out, 0); return true; }
        set_expire(map_.find(a[1]), 0);
        resp::integer(out, 1);
    } else if (cmd == "TYPE") {
        if (!arity(2, 2)) return true;
        const Entry* e = find(a[1], false);
        resp::simple(out, !e ? "none" : e->hash ? "hash" : "string");
    } else if (cmd == "RENAME" || cmd == "RENAMENX") {
        if (!arity(3, 3)) return true;
        if (!find(a[1], false)) { resp::error(out, "ERR no such key"); return true; }
        if (a[1] == a[2]) { cmd == "RENAME" ? resp::simple(out, "OK") : resp::integer(out, 0); return true; }
        if (find(a[2], false)) {
            if (cmd == "RENAMENX") { resp::integer(out, 0); return true; }
            erase(map_.find(a[2]));
        }
        // Move the entry without copying the value.
        auto it = map_.find(a[1]);
        Entry moved = std::move(it->second);
        if (moved.expire_ms) ttl_.erase({moved.expire_ms, it->first});
        lru_.erase(moved.lru);
        index_bytes_ -= it->first.size() + kKeyOverhead;
        map_.erase(it);
        auto ins = map_.emplace(a[2], Entry{}).first;
        ins->second.off = moved.off;
        ins->second.len = moved.len;
        ins->second.hash = std::move(moved.hash);
        lru_.push_front(&ins->first);
        ins->second.lru = lru_.begin();
        index_bytes_ += a[2].size() + kKeyOverhead;
        if (moved.expire_ms) set_expire(ins, moved.expire_ms);
        cmd == "RENAME" ? resp::simple(out, "OK") : resp::integer(out, 1);
    } else if (cmd == "KEYS") {
        if (!arity(2, 2)) return true;
        const std::int64_t now = now_ms();
        std::vector<const std::string*> m;
        for (auto& kv : map_) {
            if (kv.second.expire_ms && kv.second.expire_ms <= now) continue;
            if (glob_match(a[1].data(), a[1].size(), kv.first.data(), kv.first.size())) m.push_back(&kv.first);
        }
        resp::array(out, m.size());
        for (auto* k : m) resp::bulk(out, *k);
    } else if (cmd == "SCAN") {
        if (!arity(2)) return true;
        cmd_scan(a, out);
    } else if (cmd == "DBSIZE") {
        resp::integer(out, static_cast<long long>(map_.size()));
    } else if (cmd == "FLUSHDB" || cmd == "FLUSHALL") {
        flush();
        resp::simple(out, "OK");
    } else if (cmd == "INFO") {
        resp::bulk(out, info(n > 1 ? a[1] : std::string()));
    } else if (cmd == "CONFIG") {
        if (!arity(2)) return true;
        cmd_config(a, out);
    } else if (cmd == "MEMORY") {
        if (n == 3 && upper(a[1]) == "USAGE") {
            Entry* e = find(a[2], false);
            if (!e) resp::null_bulk(out);
            else {
                std::size_t b = a[2].size() + kKeyOverhead;
                if (e->hash)
                    for (const auto& f : e->hash->fields) b += f.first.size() + kFieldOverhead + (f.second.len ? Arena::block_size(f.second.len) : 0);
                else
                    b += Arena::block_size(e->len);
                resp::integer(out, static_cast<long long>(b));
            }
        } else {
            resp::error(out, "ERR MEMORY subcommand must be USAGE");
        }
    } else if (cmd == "PING") {
        if (n > 2) { wrong_args(out, cmd); return true; }
        n == 2 ? resp::bulk(out, a[1]) : resp::simple(out, "PONG");
    } else if (cmd == "ECHO") {
        if (!arity(2, 2)) return true;
        resp::bulk(out, a[1]);
    } else if (cmd == "SELECT") {
        if (!arity(2, 2)) return true;
        a[1] == "0" ? resp::simple(out, "OK") : resp::error(out, "ERR DB index is out of range");
    } else if (cmd == "TIME") {
        const std::int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::system_clock::now().time_since_epoch()).count();
        resp::array(out, 2);
        resp::bulk(out, std::to_string(us / 1000000));
        resp::bulk(out, std::to_string(us % 1000000));
    } else if (cmd == "COMMAND") {
        resp::array(out, 0);  // clients only use it for hints
    } else if (cmd == "CLIENT") {
        const std::string sub = n > 1 ? upper(a[1]) : "";
        if (sub == "GETNAME") resp::null_bulk(out);
        else if (sub == "ID") resp::integer(out, 1);
        else resp::simple(out, "OK");
    } else if (cmd[0] == 'H' && exec_hash(cmd, a, out)) {
        // a hash command (HSET, HGET, ...)
    } else if (cmd == "PF.SIMFREE") {
        // Testing aid: pretend only N MB of RAM are free (0 = use real free RAM).
        long long mb = 0;
        if (n != 2 || !parse_ll(a[1], mb) || mb < 0) { resp::error(out, "ERR usage: PF.SIMFREE <megabytes> (0 = real)"); return true; }
        mem_->set_simulated_free(static_cast<std::size_t>(mb) << 20);
        resp::simple(out, "OK");
    } else if (cmd == "SHUTDOWN") {
        // SHUTDOWN [NOSAVE|SAVE]: with a snapshot file, saves on the way out
        // unless NOSAVE.
        if (n > 2) { wrong_args(out, cmd); return true; }
        const std::string how = n == 2 ? upper(a[1]) : "";
        if (!how.empty() && how != "NOSAVE" && how != "SAVE") { resp::error(out, "ERR syntax error"); return true; }
        if (how == "SAVE" && opt_.snapshot_path.empty()) {
            resp::error(out, "ERR no snapshot file configured (start pfcache with --snapshot FILE)");
            return true;
        }
        no_final_save_ = how == "NOSAVE";
        resp::simple(out, "OK");
        return false;
    } else if (cmd == "SAVE") {
        if (!arity(1, 1)) return true;
        std::string msg;
        if (save_snapshot(msg)) resp::simple(out, "OK");
        else resp::error(out, "ERR " + msg);
    } else if (cmd == "BGSAVE") {
        resp::error(out, "ERR BGSAVE is not supported; SAVE writes the snapshot (clients wait while it runs)");
    } else if (cmd == "LASTSAVE") {
        if (!arity(1, 1)) return true;
        resp::integer(out, last_save_ms_ / 1000);
    } else {
        --stats_.commands;
        std::string args;
        for (std::size_t i = 1; i < n && i < 4; ++i) args += "'" + a[i].substr(0, 40) + "' ";
        resp::error(out, "ERR unknown command '" + a[0].substr(0, 40) + "', with args beginning with: " + args);
    }
    return true;
}

// ---------------------------------------------------------------- hashes

bool Keyspace::wrong_type(const Entry* e, std::string& out) const {
    if (!e || !e->hash) return false;
    resp::error(out, "WRONGTYPE Operation against a key holding the wrong kind of value");
    return true;
}

// The key's hash, or map_.end() if there is none (and create is false).
// failed: the key holds a string (WRONGTYPE was written).
Keyspace::Map::iterator Keyspace::hash_key(const std::string& key, bool create, std::string& out, bool& failed) {
    failed = false;
    if (Entry* e = find(key)) {
        if (!e->hash) {  // the key holds a string
            resp::error(out, "WRONGTYPE Operation against a key holding the wrong kind of value");
            failed = true;
            return map_.end();
        }
        return map_.find(key);
    }
    if (!create) return map_.end();
    auto ins = map_.emplace(key, Entry{}).first;
    ins->second.hash = std::make_unique<HashValue>();
    lru_.push_front(&ins->first);
    ins->second.lru = lru_.begin();
    index_bytes_ += key.size() + kKeyOverhead;
    ++dirty_;
    return ins;
}

// Sets one field. The value goes into the paged arena. False: out of memory
// (the old value, if any, is kept).
bool Keyspace::hash_put(Map::iterator it, const std::string& field, const char* data, std::size_t n, bool& added) {
    HashValue& h = *it->second.hash;
    pinned_ = &it->first;  // making room must not evict the hash being written
    added = false;
    bool ok = true;
    auto f = h.fields.find(field);
    if (f != h.fields.end()) {
        HashField& hf = f->second;
        if (hf.off != Arena::kNone && n > 0 && Arena::block_size(hf.len) == Arena::block_size(n)) {
            std::memcpy(arena_->ptr(hf.off), data, n);  // same block size: in place
            mem_->enforce();
        } else {
            std::uint64_t off = Arena::kNone;
            ok = store_bytes(data, n, off);
            if (ok) {
                if (hf.off != Arena::kNone) arena_->free(hf.off, hf.len);
                hf.off = off;
            }
        }
        if (ok) {
            value_bytes_ = value_bytes_ - hf.len + n;
            hf.len = static_cast<std::uint32_t>(n);
        }
    } else {
        std::uint64_t off = Arena::kNone;
        ok = store_bytes(data, n, off);
        if (ok) {
            h.fields.emplace(field, HashField{off, static_cast<std::uint32_t>(n)});
            index_bytes_ += field.size() + kFieldOverhead;
            value_bytes_ += n;
            added = true;
        }
    }
    pinned_ = nullptr;
    if (ok) {
        ++dirty_;
        lru_.splice(lru_.begin(), lru_, it->second.lru);
    } else {
        ++stats_.oom_rejects;
    }
    return ok;
}

void Keyspace::hash_free(HashValue& h) {
    for (auto& f : h.fields) {
        if (f.second.off != Arena::kNone) arena_->free(f.second.off, f.second.len);
        value_bytes_ -= f.second.len;
        index_bytes_ -= f.first.size() + kFieldOverhead;
    }
    h.fields.clear();
}

std::string Keyspace::hash_blob(const HashValue& h) const {
    // u32 name_len | u32 value_len | name | value, per field
    std::string b;
    for (const auto& f : h.fields) {
        const std::uint32_t nl = static_cast<std::uint32_t>(f.first.size()), vl = f.second.len;
        b.append(reinterpret_cast<const char*>(&nl), 4);
        b.append(reinterpret_cast<const char*>(&vl), 4);
        b += f.first;
        if (vl) b.append(reinterpret_cast<const char*>(arena_->ptr(f.second.off)), vl);
    }
    return b;
}

// From a snapshot. False only if the blob is damaged; out of memory just
// keeps the fields that fit (as --maxmemory would).
bool Keyspace::load_hash(const std::string& key, const char* blob, std::size_t n, std::int64_t expire_ms) {
    for (std::size_t pos = 0; pos < n;) {  // check the whole blob first
        if (pos + 8 > n) return false;
        std::uint32_t nl, vl;
        std::memcpy(&nl, blob + pos, 4);
        std::memcpy(&vl, blob + pos + 4, 4);
        pos += 8;
        if (nl > n - pos || vl > n - pos - nl) return false;
        pos += nl + vl;
    }
    std::string ignore;
    bool failed = false;
    if (auto old = map_.find(key); old != map_.end()) erase(old);
    auto it = hash_key(key, true, ignore, failed);
    for (std::size_t pos = 0; pos < n;) {
        std::uint32_t nl, vl;
        std::memcpy(&nl, blob + pos, 4);
        std::memcpy(&vl, blob + pos + 4, 4);
        pos += 8;
        bool added = false;
        if (!hash_put(it, std::string(blob + pos, nl), blob + pos + nl, vl, added)) break;
        pos += nl + vl;
    }
    if (it->second.hash->fields.empty()) erase(it);
    else if (expire_ms) set_expire(it, expire_ms);
    return true;
}

namespace {

// Shortest of %.15g..%.17g that reads back as the same number (0.1+0.2 -> "0.3").
std::string fmt_double(double v) {
    char b[64];
    for (int prec = 15; prec <= 17; ++prec) {
        std::snprintf(b, sizeof b, "%.*g", prec, v);
        if (std::strtod(b, nullptr) == v) break;
    }
    return b;
}

}  // namespace

bool Keyspace::exec_hash(const std::string& cmd, const std::vector<std::string>& a, std::string& out) {
    const std::size_t n = a.size();
    auto args = [&](std::size_t lo, std::size_t hi = 0) {
        if (n < lo || (hi && n > hi)) { wrong_args(out, cmd); return false; }
        return true;
    };
    bool failed = false;
    auto existing = [&]() -> HashValue* {  // nullptr: missing, or WRONGTYPE written (failed)
        auto it = hash_key(a[1], false, out, failed);
        return it == map_.end() ? nullptr : it->second.hash.get();
    };
    auto value_of = [&](const HashField& f) {
        return f.len ? std::string(reinterpret_cast<const char*>(arena_->ptr(f.off)), f.len) : std::string();
    };

    if (cmd == "HSET" || cmd == "HMSET") {
        if (n < 4 || n % 2 != 0) { wrong_args(out, cmd); return true; }
        auto it = hash_key(a[1], true, out, failed);
        if (failed) return true;
        long long added = 0;
        for (std::size_t i = 2; i + 1 < n; i += 2) {
            bool add = false;
            if (!hash_put(it, a[i], a[i + 1].data(), a[i + 1].size(), add)) {
                if (it->second.hash->fields.empty()) erase(it);
                resp::error(out, kOom);
                return true;
            }
            added += add;
        }
        cmd == "HSET" ? resp::integer(out, added) : resp::simple(out, "OK");
    } else if (cmd == "HSETNX") {
        if (!args(4, 4)) return true;
        auto it = hash_key(a[1], true, out, failed);
        if (failed) return true;
        if (it->second.hash->fields.count(a[2])) { resp::integer(out, 0); return true; }
        bool add = false;
        if (!hash_put(it, a[2], a[3].data(), a[3].size(), add)) {
            if (it->second.hash->fields.empty()) erase(it);
            resp::error(out, kOom);
            return true;
        }
        resp::integer(out, 1);
    } else if (cmd == "HGET") {
        if (!args(3, 3)) return true;
        HashValue* h = existing();
        if (failed) return true;
        auto f = h ? h->fields.find(a[2]) : decltype(h->fields.end()){};
        if (!h || f == h->fields.end()) { ++stats_.misses; resp::null_bulk(out); return true; }
        ++stats_.hits;
        resp::bulk(out, value_of(f->second));
    } else if (cmd == "HMGET") {
        if (!args(3)) return true;
        HashValue* h = existing();
        if (failed) return true;
        resp::array(out, n - 2);
        for (std::size_t i = 2; i < n; ++i) {
            auto f = h ? h->fields.find(a[i]) : decltype(h->fields.end()){};
            if (!h || f == h->fields.end()) { ++stats_.misses; resp::null_bulk(out); continue; }
            ++stats_.hits;
            resp::bulk(out, value_of(f->second));
        }
    } else if (cmd == "HDEL") {
        if (!args(3)) return true;
        auto it = hash_key(a[1], false, out, failed);
        if (failed) return true;
        long long c = 0;
        if (it != map_.end()) {
            HashValue& h = *it->second.hash;
            for (std::size_t i = 2; i < n; ++i) {
                auto f = h.fields.find(a[i]);
                if (f == h.fields.end()) continue;
                if (f->second.off != Arena::kNone) arena_->free(f->second.off, f->second.len);
                value_bytes_ -= f->second.len;
                index_bytes_ -= f->first.size() + kFieldOverhead;
                h.fields.erase(f);
                ++c;
            }
            if (c) ++dirty_;
            if (h.fields.empty()) erase(it);  // as in Redis, an empty hash is no key at all
        }
        resp::integer(out, c);
    } else if (cmd == "HEXISTS") {
        if (!args(3, 3)) return true;
        HashValue* h = existing();
        if (failed) return true;
        resp::integer(out, h && h->fields.count(a[2]) ? 1 : 0);
    } else if (cmd == "HLEN") {
        if (!args(2, 2)) return true;
        HashValue* h = existing();
        if (failed) return true;
        resp::integer(out, h ? static_cast<long long>(h->fields.size()) : 0);
    } else if (cmd == "HSTRLEN") {
        if (!args(3, 3)) return true;
        HashValue* h = existing();
        if (failed) return true;
        auto f = h ? h->fields.find(a[2]) : decltype(h->fields.end()){};
        resp::integer(out, h && f != h->fields.end() ? f->second.len : 0);
    } else if (cmd == "HGETALL" || cmd == "HKEYS" || cmd == "HVALS") {
        if (!args(2, 2)) return true;
        HashValue* h = existing();
        if (failed) return true;
        const std::size_t c = h ? h->fields.size() : 0;
        h ? ++stats_.hits : ++stats_.misses;
        if (cmd == "HGETALL") resp::map(out, c);
        else resp::array(out, c);
        if (h)
            for (const auto& f : h->fields) {
                if (cmd != "HVALS") resp::bulk(out, f.first);
                if (cmd != "HKEYS") resp::bulk(out, value_of(f.second));
            }
    } else if (cmd == "HINCRBY" || cmd == "HINCRBYFLOAT") {
        if (!args(4, 4)) return true;
        auto it = hash_key(a[1], true, out, failed);
        if (failed) return true;
        HashValue& h = *it->second.hash;
        auto f = h.fields.find(a[2]);
        const std::string cur = f == h.fields.end() ? std::string("0") : value_of(f->second);
        std::string next;
        if (cmd == "HINCRBY") {
            long long v = 0, by = 0;
            if (!parse_ll(a[3], by)) { resp::error(out, kNotInt); }
            else if (!parse_ll(cur, v)) { resp::error(out, "ERR hash value is not an integer"); }
            else if ((by > 0 && v > LLONG_MAX - by) || (by < 0 && v < LLONG_MIN - by)) {
                resp::error(out, "ERR increment or decrement would overflow");
            } else {
                next = std::to_string(v + by);
            }
        } else {
            char* e1 = nullptr;
            char* e2 = nullptr;
            const double by = std::strtod(a[3].c_str(), &e1);
            const double v = std::strtod(cur.c_str(), &e2);
            if (a[3].empty() || *e1 || !std::isfinite(by)) resp::error(out, "ERR value is not a valid float");
            else if (cur.empty() || *e2 || !std::isfinite(v)) resp::error(out, "ERR hash value is not a float");
            else if (!std::isfinite(v + by)) resp::error(out, "ERR increment would produce NaN or Infinity");
            else next = fmt_double(v + by);
        }
        if (next.empty()) {
            if (h.fields.empty()) erase(it);
            return true;
        }
        bool add = false;
        if (!hash_put(it, a[2], next.data(), next.size(), add)) {
            if (it->second.hash->fields.empty()) erase(it);
            resp::error(out, kOom);
            return true;
        }
        if (cmd == "HINCRBY") resp::integer(out, std::stoll(next));
        else resp::bulk(out, next);
    } else if (cmd == "HSCAN") {
        // HSCAN key cursor [MATCH pattern] [COUNT n] [NOVALUES]. Like Redis
        // does for small hashes, the whole hash comes back in one call, with
        // cursor 0 ("finished"); COUNT is only a hint.
        if (!args(3)) return true;
        long long cur = 0;
        if (!parse_ll(a[2], cur) || cur < 0) { resp::error(out, "ERR invalid cursor"); return true; }
        std::string pat;
        bool novalues = false;
        for (std::size_t i = 3; i < n; ++i) {
            const std::string o = upper(a[i]);
            if (o == "MATCH" && i + 1 < n) pat = a[++i];
            else if (o == "COUNT" && i + 1 < n) {
                long long c = 0;
                if (!parse_ll(a[++i], c) || c < 1) { resp::error(out, "ERR syntax error"); return true; }
            } else if (o == "NOVALUES") novalues = true;
            else { resp::error(out, "ERR syntax error"); return true; }
        }
        HashValue* h = existing();
        if (failed) return true;
        std::vector<const std::pair<const std::string, HashField>*> m;
        if (h && cur == 0)
            for (const auto& f : h->fields)
                if (pat.empty() || glob_match(pat.data(), pat.size(), f.first.data(), f.first.size())) m.push_back(&f);
        resp::array(out, 2);
        resp::bulk(out, "0");
        resp::array(out, m.size() * (novalues ? 1 : 2));
        for (auto* f : m) {
            resp::bulk(out, f->first);
            if (!novalues) resp::bulk(out, value_of(f->second));
        }
    } else {
        return false;  // not a hash command
    }
    return true;
}

// ---------------------------------------------------------------- reporting

std::string Keyspace::info(const std::string& section) const {
    const std::string sec = [&] {
        std::string s = section;
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }();
    const bool all = sec.empty() || sec == "all" || sec == "everything" || sec == "default";
    auto want = [&](const char* s) { return all || sec == s; };
    const MemoryReport r = mem_->report();
    const std::size_t ps = page_size();
    const std::size_t pages_ram = mem_->pager()->committed() * ps;
    const std::size_t stored = mem_->stored_bytes();
    const std::size_t used = mem_->ram_in_use() + index_bytes_;
    const std::size_t plain = arena_->live_bytes() + index_bytes_;  // what an ordinary cache would hold in RAM
    const char* st = state();

    std::string o;
    char b[256];
    auto line = [&](const char* k, const std::string& v) { o += k; o += ':'; o += v; o += "\r\n"; };
    auto num = [&](const char* k, unsigned long long v) { line(k, std::to_string(v)); };
    if (want("server")) {
        o += "# Server\r\n";
        line("redis_version", "7.0.0");
        line("pageforge_version", "1.0.0");
        line("os", "Windows");
        line("arch_bits", "64");
        num("process_id", GetCurrentProcessId());
        num("uptime_in_seconds", static_cast<unsigned long long>((now_ms() - start_ms_) / 1000));
        o += server_info;
        o += "\r\n";
    }
    if (want("memory")) {
        o += "# Memory\r\n";
        num("used_memory", used);
        line("used_memory_human", human(static_cast<double>(used)));
        num("used_memory_dataset", value_bytes_);
        num("used_memory_plain_equivalent", plain);
        line("used_memory_plain_equivalent_human", human(static_cast<double>(plain)));
        num("maxmemory", opt_.max_memory_bytes);
        line("maxmemory_human", human(static_cast<double>(opt_.max_memory_bytes)));
        line("maxmemory_policy", "allkeys-lru");
        o += "\r\n";
    }
    if (want("pageforge")) {
        o += "# PageForge\r\n";
        line("pf_state", st);
        num("pf_ram_pages_bytes", pages_ram);
        num("pf_compressed_bytes", stored);
        num("pf_index_bytes", index_bytes_);
        num("pf_budget_bytes", mem_->ram_budget() + index_bytes_);
        num("pf_free_ram_bytes", mem_->free_ram_bytes());
        std::snprintf(b, sizeof b, "%.2f", used ? static_cast<double>(plain) / static_cast<double>(used) : 1.0);
        line("pf_saving_factor", b);
        num("pf_arena_live_bytes", arena_->live_bytes());
        num("pf_arena_free_bytes", arena_->free_bytes());
        num("pf_arena_high_water", arena_->high_water());
        num("pf_capacity_bytes", arena_->capacity());
        num("pf_major_faults", r.major_faults);
        num("pf_minor_faults", r.minor_faults);
        num("pf_prefetched", r.prefetched);
        num("pf_page_evictions", r.evictions);
        num("pf_cap_changes", r.cap_changes);
        std::snprintf(b, sizeof b, "%.1f", r.compress_ms);
        line("pf_compress_ms", b);
        std::snprintf(b, sizeof b, "%.1f", r.decompress_ms);
        line("pf_decompress_ms", b);
        o += "\r\n";
    }
    if (want("persistence")) {
        o += "# Persistence\r\n";
        line("loading", "0");
        line("snapshot_file", opt_.snapshot_path.c_str());
        num("save_every_seconds", static_cast<std::uint64_t>(opt_.snapshot_path.empty() ? 0 : opt_.save_every_s));
        num("rdb_changes_since_last_save", dirty_);
        num("rdb_last_save_time", static_cast<std::uint64_t>(last_save_ms_ / 1000));
        line("rdb_last_bgsave_status", last_save_ok_ ? "ok" : "err");
        std::snprintf(b, sizeof b, "%.1f", last_save_dur_ms_);
        line("pf_last_save_ms", b);
        std::snprintf(b, sizeof b, "%.1f", last_fsync_ms_);
        line("pf_last_fsync_ms", b);
        num("pf_last_save_keys", last_save_keys_);
        num("pf_last_save_bytes", last_save_bytes_);
        num("pf_loaded_keys", loaded_keys_);
        std::snprintf(b, sizeof b, "%.1f", load_ms_);
        line("pf_load_ms", b);
        o += "\r\n";
    }
    if (want("stats")) {
        o += "# Stats\r\n";
        num("total_commands_processed", stats_.commands);
        num("keyspace_hits", stats_.hits);
        num("keyspace_misses", stats_.misses);
        num("expired_keys", stats_.expired_keys);
        num("evicted_keys", stats_.evicted_keys);
        num("oom_rejects", stats_.oom_rejects);
        o += "\r\n";
    }
    if (want("keyspace")) {
        o += "# Keyspace\r\n";
        if (!map_.empty()) {
            std::snprintf(b, sizeof b, "db0:keys=%zu,expires=%zu,avg_ttl=0\r\n", map_.size(), ttl_.size());
            o += b;
        }
    }
    return o;
}

const char* Keyspace::state() const {
    if (mem_->must_shed()) return "shedding";
    // Compressing when the RAM limit is below the pages the values occupy.
    const std::size_t used_pages = (arena_->high_water() + page_size() - 1) / page_size();
    return mem_->pager()->cap() < used_pages ? "compressing" : "relaxed";
}

std::string Keyspace::stats_json() const {
    const MemoryReport r = mem_->report();
    const std::size_t pages_ram = mem_->pager()->committed() * page_size();
    const std::size_t stored = mem_->stored_bytes();
    return Json()
        .str("type", "cache")
        .sint("t", now_ms() - start_ms_)
        .integer("keys", map_.size())
        .integer("values", value_bytes_)
        .integer("plain", arena_->live_bytes() + index_bytes_)
        .integer("used", mem_->ram_in_use() + index_bytes_)
        .integer("ram_pages", pages_ram)
        .integer("stored", stored)
        .integer("index", index_bytes_)
        .integer("budget", mem_->ram_budget() + index_bytes_)
        .integer("free_ram", mem_->free_ram_bytes())
        .integer("maxmemory", opt_.max_memory_bytes)
        .str("state", state())
        .integer("commands", stats_.commands)
        .integer("hits", stats_.hits)
        .integer("misses", stats_.misses)
        .integer("evicted", stats_.evicted_keys)
        .integer("expired", stats_.expired_keys)
        .integer("faults", r.major_faults)
        .integer("page_evictions", r.evictions)
        .done();
}

}  // namespace pf
