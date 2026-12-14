// Keyspace: the cache's data. Keys and the index live in ordinary memory; every
// VALUE lives in a pf::Memory region (through Arena), so values nobody reads
// are compressed by PageForge when RAM gets tight.
//
// What happens as RAM shrinks:
//   1. plenty free     -> values sit in RAM, as in any in-memory cache;
//   2. RAM gets tight  -> PageForge compresses cold pages (LZ4), the cache keeps
//                         every key and answers from compressed pages on demand;
//   3. still too tight -> (compressed copies alone fill the budget) the cache
//                         drops least-recently-used keys, like Redis' allkeys-lru.
//
// NOT thread-safe: exactly one thread (the server's data thread) calls it.
#pragma once
#include <cstdint>
#include <list>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "cache/arena.hpp"
#include "lib/memory.hpp"

namespace pf {

struct CacheOptions {
    std::size_t capacity_bytes = 2048ull << 20;  // address space reserved for values
    std::size_t max_memory_bytes = 0;            // total RAM limit (0 = only free RAM limits us)
    std::size_t reserve_bytes = 0;               // RAM to leave for other programs (0 = auto)
    // Keep at least this much of the values uncompressed. 0 = auto: 8 MB, or a
    // tenth of max_memory_bytes if that is less (so a small limit is spent on
    // keeping keys, not on a hot area).
    std::size_t min_ram_bytes = 0;
    std::size_t simulated_free_bytes = 0;        // tests/demos: pretend this much RAM is free
    bool compress = true;
    // Persistence (snapshot.cpp). Empty path = keep nothing across restarts.
    std::string snapshot_path;
    int save_every_s = 300;  // write a snapshot this often if anything changed (0 = only SAVE and shutdown)
};

// A hash (HSET/HGET...): field names in ordinary memory, like keys; field
// VALUES in the paged arena, so cold ones are compressed like string values.
struct HashField {
    std::uint64_t off = Arena::kNone;
    std::uint32_t len = 0;
};
struct HashValue {
    std::unordered_map<std::string, HashField> fields;
};

struct CacheStats {
    std::uint64_t commands = 0, hits = 0, misses = 0;
    std::uint64_t expired_keys = 0, evicted_keys = 0, oom_rejects = 0;
};

class Keyspace {
public:
    explicit Keyspace(const CacheOptions& opt);
    ~Keyspace();

    // Must be called once on the data thread before exec().
    void attach_thread();

    // Runs one command, appending the RESP reply to out. Returns false for
    // SHUTDOWN (the reply is already written).
    bool exec(const std::vector<std::string>& argv, std::string& out);

    // Periodic work (every ~50 ms): delete expired keys, shed LRU keys when
    // compression alone cannot stay inside the RAM budget.
    void housekeeping();

    std::size_t keys() const { return map_.size(); }
    const CacheStats& stats() const { return stats_; }
    Memory& memory() { return *mem_; }
    const Arena& arena() const { return *arena_; }
    std::size_t index_bytes() const { return index_bytes_; }
    std::size_t logical_bytes() const { return value_bytes_; }  // sum of value lengths
    std::string info(const std::string& section) const;
    std::string stats_json() const;  // one line for the dashboard
    // relaxed: everything fits in RAM; compressing: cold values are compressed;
    // shedding: compression is not enough, LRU keys are being dropped.
    const char* state() const;

    static std::int64_t now_ms();  // Unix time in ms
    static bool glob_match(const char* pat, std::size_t plen, const char* s, std::size_t slen, bool nocase = false);

    // Extra lines for INFO (set by the server: clients, port, ...).
    std::string server_info;

    // Persistence (snapshot.cpp). Both run on the data thread.
    // Loads the snapshot file if there is one. msg says what happened. A
    // damaged file is renamed to FILE.bad and the cache starts empty
    // (returns false).
    bool load_snapshot(std::string& msg);
    // Writes every key to the snapshot file: a temp file, flushed to disk,
    // then atomically renamed over the old one, so a crash never leaves a
    // half-written snapshot. msg says what happened.
    bool save_snapshot(std::string& msg);
    // On exit: saves if anything changed, unless SHUTDOWN NOSAVE said not to.
    // Returns an empty string when it did nothing.
    std::string final_save();

private:
    struct Entry {
        std::uint64_t off = Arena::kNone;  // string value (unused for a hash)
        std::uint32_t len = 0;
        std::int64_t expire_ms = 0;  // 0 = never
        std::list<const std::string*>::iterator lru;
        std::unique_ptr<HashValue> hash;  // set: this key holds a hash
    };
    using Map = std::unordered_map<std::string, Entry>;

    Entry* find(const std::string& key, bool touch = true);  // nullptr if missing/expired
    void erase(Map::iterator it);
    bool set_value(const std::string& key, const char* data, std::size_t n, std::int64_t expire_ms, bool keep_ttl);
    bool alloc_value(std::size_t n, std::uint64_t& off);  // evicts LRU keys if it must
    bool evict_one();  // least-recently-used key
    void set_expire(Map::iterator it, std::int64_t at);
    std::string read(const Entry& e) const;
    void flush();
    // Copies n bytes into the arena (dropping LRU keys first if over the
    // limit). off = kNone for n == 0. False if even an empty cache cannot hold it.
    bool store_bytes(const char* data, std::size_t n, std::uint64_t& off);

    // hashes (keyspace.cpp, "hashes")
    bool wrong_type(const Entry* e, std::string& out) const;  // writes WRONGTYPE for a hash
    Map::iterator hash_key(const std::string& key, bool create, std::string& out, bool& failed);
    bool hash_put(Map::iterator it, const std::string& field, const char* data, std::size_t n, bool& added);
    void hash_free(HashValue& h);
    bool exec_hash(const std::string& cmd, const std::vector<std::string>& a, std::string& out);
    std::string hash_blob(const HashValue& h) const;                   // for snapshots
    bool load_hash(const std::string& key, const char* blob, std::size_t n, std::int64_t expire_ms);

    // command helpers
    void cmd_set(const std::vector<std::string>& a, std::string& out);
    void cmd_incr(const std::string& key, long long by, std::string& out);
    void cmd_expire(const std::vector<std::string>& a, std::string& out, bool ms, bool at);
    void cmd_ttl(const std::string& key, std::string& out, bool ms);
    void cmd_scan(const std::vector<std::string>& a, std::string& out);
    void cmd_config(const std::vector<std::string>& a, std::string& out);

    CacheOptions opt_;
    std::unique_ptr<Memory> mem_;
    std::unique_ptr<Arena> arena_;
    Map map_;
    std::list<const std::string*> lru_;                 // front = most recent
    std::set<std::pair<std::int64_t, std::string>> ttl_;  // (expire_ms, key)
    std::size_t index_bytes_ = 0, value_bytes_ = 0;
    const std::string* pinned_ = nullptr;  // key being changed: LRU eviction must skip it
    std::int64_t last_shed_ms_ = 0, start_ms_ = 0, over_since_ms_ = 0;
    CacheStats stats_;
    // persistence
    std::uint64_t dirty_ = 0;  // changes since the last snapshot
    bool no_final_save_ = false, last_save_ok_ = true;
    std::int64_t last_save_ms_ = 0, last_save_try_ms_ = 0;
    double last_save_dur_ms_ = 0, last_fsync_ms_ = 0, load_ms_ = 0;
    std::uint64_t last_save_keys_ = 0, last_save_bytes_ = 0, loaded_keys_ = 0;
};

}  // namespace pf
