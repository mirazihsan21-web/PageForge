// Persistence: the cache's keys and values in one snapshot file, so a restart
// (or a reboot, for the Windows service) does not start from empty.
//
// Writing, crash-safe in the classic way:
//   1. write everything to FILE.tmp;
//   2. FlushFileBuffers: the bytes are on the disk, not just in Windows'
//      file cache (the Windows fsync);
//   3. MoveFileEx(FILE.tmp -> FILE, REPLACE_EXISTING | WRITE_THROUGH): an
//      atomic rename. A crash at any moment leaves either the old snapshot or
//      the new one, never half of one.
// The data thread builds the file in 1 MB chunks and a writer thread writes
// them to disk, connected by the semaphore bounded buffer (producer-consumer),
// so encoding and disk writes overlap.
//
// Format (little-endian):
//   "PFSNAP01" | u64 created_unix_ms
//   per key:  u8 type (1 string, 2 hash) | u8 compressed | u32 key_len | i64 expire_unix_ms (0 = never)
//             | u32 value_len | u32 stored_len | key | stored bytes (LZ4 if compressed)
//   end:      u8 0xFF | u64 key_count | u32 CRC-32 of everything after the header
// Keys are written from least to most recently used, so loading them in file
// order rebuilds the same LRU order (and, under a smaller --maxmemory, keeps
// the hottest keys).
#include "cache/keyspace.hpp"

#include "common.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#include "lz4.h"
#include "vm/bounded_queue.hpp"

namespace pf {

namespace {

constexpr char kMagic[8] = {'P', 'F', 'S', 'N', 'A', 'P', '0', '1'};
constexpr std::size_t kChunk = 1 << 20;
constexpr std::uint32_t kMaxLen = 512u << 20;  // Redis' largest value

std::uint32_t crc32(std::uint32_t crc, const void* data, std::size_t n) {
    static std::uint32_t table[256];
    static const bool ready = [] {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        return true;
    }();
    (void)ready;
    const auto* p = static_cast<const unsigned char*>(data);
    crc = ~crc;
    for (std::size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string win_err(DWORD e) { return "Windows error " + std::to_string(e); }

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

template <typename T>
void put(std::string& b, T v) { b.append(reinterpret_cast<const char*>(&v), sizeof v); }

// Buffered sequential reader.
class Reader {
public:
    explicit Reader(HANDLE h) : h_(h), buf_(kChunk) {}
    // Pointer to the next n bytes, or nullptr at end of file / on error.
    const char* take(std::size_t n) {
        if (end_ - pos_ < n) {
            std::memmove(buf_.data(), buf_.data() + pos_, end_ - pos_);
            end_ -= pos_;
            pos_ = 0;
            if (buf_.size() < n) buf_.resize(n);
            while (end_ < n) {
                DWORD got = 0;
                const DWORD want = static_cast<DWORD>(std::min<std::size_t>(buf_.size() - end_, 1u << 30));
                if (!ReadFile(h_, buf_.data() + end_, want, &got, nullptr) || got == 0) return nullptr;
                end_ += got;
            }
        }
        const char* p = buf_.data() + pos_;
        pos_ += n;
        return p;
    }
    template <typename T>
    bool get(T& v) {
        const char* p = take(sizeof v);
        if (!p) return false;
        std::memcpy(&v, p, sizeof v);
        return true;
    }

private:
    HANDLE h_;
    std::vector<char> buf_;
    std::size_t pos_ = 0, end_ = 0;
};

}  // namespace

bool Keyspace::save_snapshot(std::string& msg) {
    const auto t0 = std::chrono::steady_clock::now();
    last_save_try_ms_ = now_ms();
    if (opt_.snapshot_path.empty()) {
        msg = "no snapshot file configured (start pfcache with --snapshot FILE)";
        return false;
    }
    const std::wstring path = widen(opt_.snapshot_path), tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        last_save_ok_ = false;
        msg = "cannot create " + opt_.snapshot_path + ".tmp (" + win_err(GetLastError()) + ")";
        return false;
    }

    // Writer thread: the consumer. It takes full chunks off the bounded
    // buffer and writes them; nullptr means "done".
    BoundedQueue<std::string*> q(4);
    std::atomic<DWORD> write_error{0};
    std::uint64_t bytes = 0;
    std::thread writer([&] {
        for (;;) {
            std::string* c = q.pop();
            if (!c) return;
            const char* p = c->data();
            std::size_t left = c->size();
            while (left && !write_error) {
                DWORD done = 0;
                if (!WriteFile(h, p, static_cast<DWORD>(std::min<std::size_t>(left, 1u << 30)), &done, nullptr) ||
                    done == 0) {
                    const DWORD e = GetLastError();
                    write_error = e ? e : static_cast<DWORD>(ERROR_WRITE_FAULT);
                    break;
                }
                p += done;
                left -= done;
                bytes += done;
            }
            delete c;
        }
    });

    // The data thread is the producer.
    std::string* cur = new std::string;
    cur->reserve(kChunk + 64 * 1024);
    cur->append(kMagic, sizeof kMagic);
    put<std::int64_t>(*cur, now_ms());
    std::uint32_t crc = 0;
    std::size_t crc_from = cur->size();  // header is not in the CRC
    auto ship = [&] {
        crc = crc32(crc, cur->data() + crc_from, cur->size() - crc_from);
        q.push(cur);
        cur = new std::string;
        cur->reserve(kChunk + 64 * 1024);
        crc_from = 0;
    };
    std::vector<char> lz;
    const std::int64_t now = now_ms();
    std::uint64_t count = 0;
    for (auto li = lru_.rbegin(); li != lru_.rend(); ++li) {  // oldest first
        const std::string& key = **li;
        const Entry& e = map_.find(key)->second;
        if (e.expire_ms && e.expire_ms <= now) continue;
        // A string's value as it is; a hash as one blob of its fields.
        std::string blob;
        if (e.hash) blob = hash_blob(*e.hash);
        const std::uint32_t len = e.hash ? static_cast<std::uint32_t>(blob.size()) : e.len;
        const char* val = e.hash ? blob.data() : e.len ? reinterpret_cast<const char*>(arena_->ptr(e.off)) : "";
        const char* stored = val;
        std::uint32_t stored_len = len;
        std::uint8_t comp = 0;
        if (len >= 64) {
            const int bound = LZ4_compressBound(static_cast<int>(len));
            if (lz.size() < static_cast<std::size_t>(bound)) lz.resize(static_cast<std::size_t>(bound));
            const int c = LZ4_compress_default(val, lz.data(), static_cast<int>(len), bound);
            if (c > 0 && static_cast<std::uint32_t>(c) < len) {
                stored = lz.data();
                stored_len = static_cast<std::uint32_t>(c);
                comp = 1;
            }
        }
        put<std::uint8_t>(*cur, e.hash ? 2 : 1);
        put<std::uint8_t>(*cur, comp);
        put<std::uint32_t>(*cur, static_cast<std::uint32_t>(key.size()));
        put<std::int64_t>(*cur, e.expire_ms);
        put<std::uint32_t>(*cur, len);
        put<std::uint32_t>(*cur, stored_len);
        cur->append(key);
        cur->append(stored, stored_len);
        ++count;
        if (cur->size() >= kChunk) ship();
        if (write_error) break;
    }
    put<std::uint8_t>(*cur, 0xFF);
    put<std::uint64_t>(*cur, count);
    crc = crc32(crc, cur->data() + crc_from, cur->size() - crc_from);
    put<std::uint32_t>(*cur, crc);
    q.push(cur);
    q.push(nullptr);
    writer.join();

    const auto tf = std::chrono::steady_clock::now();
    const bool flushed = !write_error && FlushFileBuffers(h);
    if (!write_error && !flushed) write_error = GetLastError();
    const double fsync_ms = ms_since(tf);
    CloseHandle(h);
    if (write_error) {
        DeleteFileW(tmp.c_str());
        last_save_ok_ = false;
        msg = "writing the snapshot failed (" + win_err(write_error.load()) + "); the previous snapshot is kept";
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD e = GetLastError();
        DeleteFileW(tmp.c_str());
        last_save_ok_ = false;
        msg = "cannot replace " + opt_.snapshot_path + " (" + win_err(e) + "); the previous snapshot is kept";
        return false;
    }
    last_save_ok_ = true;
    last_save_ms_ = now_ms();
    dirty_ = 0;
    last_save_keys_ = count;
    last_save_bytes_ = bytes;
    last_fsync_ms_ = fsync_ms;
    last_save_dur_ms_ = ms_since(t0);
    char b[256];
    std::snprintf(b, sizeof b, "saved %llu keys (%.1f MB on disk) to %s in %.0f ms (flush to disk %.0f ms)",
                  static_cast<unsigned long long>(count), bytes / 1048576.0, opt_.snapshot_path.c_str(),
                  last_save_dur_ms_, fsync_ms);
    msg = b;
    return true;
}

bool Keyspace::load_snapshot(std::string& msg) {
    msg.clear();
    if (opt_.snapshot_path.empty()) return true;
    const auto t0 = std::chrono::steady_clock::now();
    const std::wstring path = widen(opt_.snapshot_path);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
            msg = "no snapshot at " + opt_.snapshot_path + " yet; starting empty";
            return true;
        }
        msg = "cannot open " + opt_.snapshot_path + " (" + win_err(e) + "); starting empty";
        return false;
    }

    Reader r(h);
    std::string problem;
    std::uint64_t count = 0, skipped = 0, rejected = 0;
    std::vector<char> raw;
    const std::int64_t now = now_ms();
    std::uint32_t crc = 0;
    const char* hdr = r.take(sizeof kMagic + 8);
    if (!hdr || std::memcmp(hdr, kMagic, sizeof kMagic) != 0) problem = "not a pfcache snapshot";
    while (problem.empty()) {
        std::uint8_t type = 0;
        if (!r.get(type)) { problem = "the file ends too early"; break; }
        if (type == 0xFF) {
            crc = crc32(crc, &type, 1);
            std::uint64_t n = 0;
            std::uint32_t want = 0;
            if (!r.get(n)) { problem = "the file ends too early"; break; }
            crc = crc32(crc, &n, sizeof n);
            if (!r.get(want)) { problem = "the file ends too early"; break; }
            if (n != count) problem = "key count does not match";
            else if (want != crc) problem = "checksum does not match (the file is damaged)";
            break;
        }
        const bool known = type == 1 || type == 2;  // string, hash
        const char* head = known ? r.take(21) : nullptr;  // comp 1, klen 4, expire 8, len 4, stored 4
        if (!head) { problem = known ? "the file ends too early" : "unknown record type"; break; }
        crc = crc32(crc, &type, 1);
        crc = crc32(crc, head, 21);
        std::uint8_t comp;
        std::uint32_t klen, len, slen;
        std::int64_t expire;
        std::memcpy(&comp, head, 1);
        std::memcpy(&klen, head + 1, 4);
        std::memcpy(&expire, head + 5, 8);
        std::memcpy(&len, head + 13, 4);
        std::memcpy(&slen, head + 17, 4);
        if (klen > kMaxLen || len > kMaxLen || slen > kMaxLen || comp > 1 || (!comp && slen != len)) {
            problem = "a record has impossible sizes";
            break;
        }
        const char* kp = r.take(static_cast<std::size_t>(klen) + slen);
        if (!kp) { problem = "the file ends too early"; break; }
        crc = crc32(crc, kp, static_cast<std::size_t>(klen) + slen);
        std::string key(kp, klen);
        const char* val = kp + klen;
        if (comp) {
            if (raw.size() < len) raw.resize(len);
            const int got = LZ4_decompress_safe(val, raw.data(), static_cast<int>(slen), static_cast<int>(len));
            if (got != static_cast<int>(len)) { problem = "a compressed value is damaged"; break; }
            val = raw.data();
        }
        ++count;
        if (expire && expire <= now) { ++skipped; continue; }
        if (type == 2) {
            if (!load_hash(key, val, len, expire)) { problem = "a hash record is damaged"; break; }
        } else if (!set_value(key, val, len, expire, false)) {
            ++rejected;
        }
    }
    CloseHandle(h);
    load_ms_ = ms_since(t0);
    if (!problem.empty()) {
        // Never serve half a snapshot, and never overwrite the evidence.
        flush();
        const std::wstring bad = path + L".bad";
        MoveFileExW(path.c_str(), bad.c_str(), MOVEFILE_REPLACE_EXISTING);
        loaded_keys_ = 0;
        dirty_ = 0;
        msg = "snapshot " + opt_.snapshot_path + " is unusable: " + problem + ". It was renamed to " +
              opt_.snapshot_path + ".bad and the cache starts empty";
        return false;
    }
    loaded_keys_ = map_.size();
    dirty_ = 0;
    last_save_ms_ = now_ms();
    char b[320];
    std::snprintf(b, sizeof b, "loaded %llu keys from %s in %.0f ms", static_cast<unsigned long long>(map_.size()),
                  opt_.snapshot_path.c_str(), load_ms_);
    msg = b;
    if (skipped || rejected || stats_.evicted_keys) {
        std::snprintf(b, sizeof b, " (%llu had expired, %llu did not fit, %llu dropped by --maxmemory)",
                      static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(rejected),
                      static_cast<unsigned long long>(stats_.evicted_keys));
        msg += b;
    }
    return true;
}

std::string Keyspace::final_save() {
    if (opt_.snapshot_path.empty() || no_final_save_ || dirty_ == 0) return {};
    std::string msg;
    save_snapshot(msg);
    return msg;
}

}  // namespace pf
