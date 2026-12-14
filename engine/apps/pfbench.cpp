// pfbench: load tester and data checker for pfcache (or any Redis server).
//
//   pfbench bench  [--clients 50] [--requests 200000] [--pipeline 1] [--size 1000]
//                  [--keys 100000] [--get-ratio 0.9]         -> ops/sec, latency p50/p99
//   pfbench fill   --keys N --size S [--kind text|random]   -> writes deterministic values
//   pfbench verify --keys N --size S [--kind text|random]   -> reads them back, byte by byte
//   common: [--host 127.0.0.1] [--port 6379] [--password PW] [--json]
//
// Values are generated from the key number, so "verify" can check every byte
// that "fill" wrote - even after the server compressed or paged them.
#include "common.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Opt {
    std::string mode = "bench", host = "127.0.0.1", password, kind = "text";
    int port = 6379, clients = 50, pipeline = 1;
    long long requests = 200000, keys = 100000;
    std::size_t size = 1000;
    double get_ratio = 0.9;
    bool json = false;
};

// ---------------------------------------------------------------- values

std::uint64_t mix(std::uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Text values look like cached JSON (compress ~3-5x); random values do not compress.
std::string make_value(long long key, std::size_t size, bool text) {
    std::string v;
    v.reserve(size + 128);
    std::uint64_t s = mix(static_cast<std::uint64_t>(key));
    char buf[160];
    while (v.size() < size) {
        s = mix(s);
        if (text) {
            std::snprintf(buf, sizeof buf, "{\"id\":%lld,\"user\":\"user%05u\",\"score\":%u,\"active\":%s,\"tags\":[\"a\",\"b\"]},",
                          key, static_cast<unsigned>(s % 100000), static_cast<unsigned>((s >> 20) % 1000),
                          (s >> 40) & 1 ? "true" : "false");
            v += buf;
        } else {
            for (int i = 0; i < 8; ++i) v.push_back(static_cast<char>(s >> (i * 8)));
        }
    }
    v.resize(size);
    return v;
}

std::string key_name(long long k) { return "key:" + std::to_string(k); }

// ---------------------------------------------------------------- client

class Conn {
public:
    bool open(const Opt& o, std::string& err) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(o.host.c_str(), std::to_string(o.port).c_str(), &hints, &res) != 0 || !res) {
            err = "cannot resolve " + o.host;
            return false;
        }
        // A busy benchmark can briefly run this PC out of local client ports
        // (WSAEADDRINUSE / WSAENOBUFS). That is the client machine's limit, not
        // the server's, so wait a moment and try again, as real clients do. Any
        // other failure, such as "refused", is reported at once with its code.
        bool ok = false;
        int code = 0;
        for (int attempt = 0; attempt < 5 && !ok; ++attempt) {
            if (attempt) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (s_ != INVALID_SOCKET) { closesocket(s_); s_ = INVALID_SOCKET; }
            s_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
            ok = s_ != INVALID_SOCKET && connect(s_, res->ai_addr, static_cast<int>(res->ai_addrlen)) == 0;
            if (!ok) {
                code = WSAGetLastError();
                if (code != WSAEADDRINUSE && code != WSAENOBUFS) break;
            }
        }
        freeaddrinfo(res);
        if (!ok) {
            err = "cannot connect to " + o.host + ":" + std::to_string(o.port) +
                  " (Windows error " + std::to_string(code) + "; is pfcache running?)";
            return false;
        }
        BOOL one = TRUE;
        setsockopt(s_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        if (!o.password.empty()) {
            std::string out;
            append_cmd(out, {"AUTH", o.password});
            std::string r;
            if (!send_all(out) || !reply(r) || r != "+OK") {
                err = "AUTH failed";
                return false;
            }
        }
        return true;
    }
    ~Conn() {
        if (s_ != INVALID_SOCKET) closesocket(s_);
    }

    static void append_cmd(std::string& out, std::initializer_list<std::string> args) {
        out += "*" + std::to_string(args.size()) + "\r\n";
        for (auto& a : args) {
            out += "$" + std::to_string(a.size()) + "\r\n";
            out += a;
            out += "\r\n";
        }
    }
    bool send_all(const std::string& d) {
        std::size_t off = 0;
        while (off < d.size()) {
            int n = send(s_, d.data() + off, static_cast<int>(d.size() - off), 0);
            if (n <= 0) return false;
            off += n;
        }
        return true;
    }
    // Reads one reply. Bulk strings come back as their payload, nil as "(nil)",
    // anything else as its first line ("+OK", "-ERR ...", ":1"). Check
    // is_error() / is_nil() rather than the text: a stored value may itself
    // start with '-' or be "(nil)".
    bool reply(std::string& r) {
        std::string line;
        if (!read_line(line)) return false;
        if (line.empty()) return false;
        type_ = line[0];
        if (line[0] == '$') {
            const long long n = std::atoll(line.c_str() + 1);
            if (n < 0) { type_ = '_'; r = "(nil)"; return true; }
            if (!fill(static_cast<std::size_t>(n) + 2)) return false;
            r.assign(buf_, pos_, static_cast<std::size_t>(n));
            pos_ += static_cast<std::size_t>(n) + 2;
            return true;
        }
        if (line[0] == '*') {  // arrays: read and discard the elements
            const long long n = std::atoll(line.c_str() + 1);
            std::string tmp;
            for (long long i = 0; i < n; ++i)
                if (!reply(tmp)) return false;
            type_ = '*';
        }
        r = line;
        return true;
    }
    bool is_error() const { return type_ == '-'; }
    bool is_nil() const { return type_ == '_'; }

private:
    bool fill(std::size_t need) {
        while (buf_.size() - pos_ < need) {
            if (pos_ > 0 && pos_ == buf_.size()) { buf_.clear(); pos_ = 0; }
            char tmp[65536];
            int n = recv(s_, tmp, sizeof tmp, 0);
            if (n <= 0) return false;
            buf_.append(tmp, n);
        }
        return true;
    }
    bool read_line(std::string& line) {
        for (;;) {
            const std::size_t e = buf_.find("\r\n", pos_);
            if (e != std::string::npos) {
                line.assign(buf_, pos_, e - pos_);
                pos_ = e + 2;
                if (pos_ > (1u << 20)) { buf_.erase(0, pos_); pos_ = 0; }
                return true;
            }
            if (!fill(buf_.size() - pos_ + 1)) return false;
        }
    }
    SOCKET s_ = INVALID_SOCKET;
    std::string buf_;
    std::size_t pos_ = 0;
    char type_ = 0;  // type byte of the last reply
};

// ---------------------------------------------------------------- modes

double pct(std::vector<float>& v, double p) {
    if (v.empty()) return 0;
    const std::size_t i = std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size())));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
    return v[i];
}

int run_bench(const Opt& o) {
    std::atomic<long long> next{0}, errors{0}, hits{0}, misses{0};
    std::vector<std::vector<float>> lat(o.clients);
    std::atomic<bool> fail{false};
    std::string fail_msg;
    const bool text = o.kind != "random";
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> ts;
    for (int c = 0; c < o.clients; ++c) {
        ts.emplace_back([&, c] {
            Conn conn;
            std::string err;
            if (!conn.open(o, err)) {
                if (!fail.exchange(true)) fail_msg = err;
                return;
            }
            std::uint64_t rng = mix(static_cast<std::uint64_t>(c) + 1);
            std::string out, r;
            lat[c].reserve(static_cast<std::size_t>(o.requests / o.clients / o.pipeline + 16));
            for (;;) {
                const long long start = next.fetch_add(o.pipeline);
                if (start >= o.requests) break;
                const long long n = std::min<long long>(o.pipeline, o.requests - start);
                out.clear();
                std::vector<char> is_get(static_cast<std::size_t>(n));
                for (long long i = 0; i < n; ++i) {
                    rng = mix(rng);
                    const long long k = static_cast<long long>(rng % static_cast<std::uint64_t>(o.keys));
                    is_get[i] = (static_cast<double>((rng >> 32) % 10000) / 10000.0) < o.get_ratio;
                    if (is_get[i]) Conn::append_cmd(out, {"GET", key_name(k)});
                    else Conn::append_cmd(out, {"SET", key_name(k), make_value(k, o.size, text)});
                }
                const auto a = std::chrono::steady_clock::now();
                if (!conn.send_all(out)) { errors += n; return; }
                for (long long i = 0; i < n; ++i) {
                    if (!conn.reply(r)) { errors += n - i; return; }
                    if (conn.is_error()) ++errors;
                    else if (is_get[i]) (conn.is_nil() ? misses : hits)++;
                }
                const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - a).count();
                lat[c].push_back(static_cast<float>(us));
            }
        });
    }
    for (auto& t : ts) t.join();
    if (fail.load()) {
        std::fprintf(stderr, "pfbench: %s\n", fail_msg.c_str());
        return 1;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::vector<float> all;
    for (auto& v : lat) all.insert(all.end(), v.begin(), v.end());
    const double ops = static_cast<double>(o.requests) / secs;
    const double p50 = pct(all, 0.50), p99 = pct(all, 0.99), p999 = pct(all, 0.999);
    if (o.json) {
        std::printf("{\"type\":\"bench\",\"clients\":%d,\"pipeline\":%d,\"size\":%zu,\"requests\":%lld,\"seconds\":%.3f,"
                    "\"ops\":%.0f,\"p50_us\":%.1f,\"p99_us\":%.1f,\"p999_us\":%.1f,\"hits\":%lld,\"misses\":%lld,\"errors\":%lld}\n",
                    o.clients, o.pipeline, o.size, o.requests, secs, ops, p50, p99, p999, hits.load(), misses.load(),
                    errors.load());
    } else {
        std::printf("%lld requests, %d clients, pipeline %d, %zu-byte values, %.0f%% GET\n", o.requests, o.clients,
                    o.pipeline, o.size, o.get_ratio * 100);
        std::printf("  throughput : %.0f requests/sec  (%.2f s)\n", ops, secs);
        std::printf("  latency    : p50 %.0f us, p99 %.0f us, p99.9 %.0f us  (per %s)\n", p50, p99, p999,
                    o.pipeline > 1 ? "pipeline batch" : "request");
        std::printf("  GET hits   : %lld, misses %lld, errors %lld\n", hits.load(), misses.load(), errors.load());
    }
    return errors.load() ? 1 : 0;
}

int run_fill_verify(const Opt& o, bool verify) {
    const bool text = o.kind != "random";
    const int threads = std::max(1, std::min<int>(o.clients, 8));
    std::atomic<long long> next{0}, bad{0}, missing{0}, errors{0};
    std::atomic<bool> fail{false};
    std::string fail_msg;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> ts;
    for (int c = 0; c < threads; ++c) {
        ts.emplace_back([&] {
            Conn conn;
            std::string err, out, r;
            if (!conn.open(o, err)) {
                if (!fail.exchange(true)) fail_msg = err;
                return;
            }
            const long long batch = 256;
            for (;;) {
                const long long s = next.fetch_add(batch);
                if (s >= o.keys) break;
                const long long e = std::min(o.keys, s + batch);
                out.clear();
                for (long long k = s; k < e; ++k) {
                    if (verify) Conn::append_cmd(out, {"GET", key_name(k)});
                    else Conn::append_cmd(out, {"SET", key_name(k), make_value(k, o.size, text)});
                }
                if (!conn.send_all(out)) { errors += e - s; return; }
                for (long long k = s; k < e; ++k) {
                    if (!conn.reply(r)) { errors += e - k; return; }
                    if (!verify) {
                        if (r != "+OK") ++errors;
                    } else if (conn.is_error()) {
                        ++errors;
                    } else if (conn.is_nil()) {
                        ++missing;
                    } else if (r != make_value(k, o.size, text)) {
                        ++bad;
                    }
                }
            }
        });
    }
    for (auto& t : ts) t.join();
    if (fail.load()) {
        std::fprintf(stderr, "pfbench: %s\n", fail_msg.c_str());
        return 1;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double mb = static_cast<double>(o.keys) * static_cast<double>(o.size) / 1048576.0;
    if (o.json) {
        std::printf("{\"type\":\"%s\",\"keys\":%lld,\"size\":%zu,\"mb\":%.1f,\"seconds\":%.3f,\"corrupt\":%lld,"
                    "\"missing\":%lld,\"errors\":%lld}\n",
                    verify ? "verify" : "fill", o.keys, o.size, mb, secs, bad.load(), missing.load(), errors.load());
    } else if (verify) {
        std::printf("verified %lld keys (%.0f MB) in %.2f s: %lld corrupt, %lld missing (evicted), %lld errors\n",
                    o.keys, mb, secs, bad.load(), missing.load(), errors.load());
        std::printf(bad.load() || errors.load() ? "RESULT: DATA ERROR\n" : "RESULT: every value that is present is byte-exact\n");
    } else {
        std::printf("wrote %lld keys (%.0f MB of %s values) in %.2f s, %lld errors\n", o.keys, mb,
                    text ? "text" : "random", secs, errors.load());
    }
    return bad.load() || errors.load() ? 1 : 0;
}

void usage() {
    std::puts(
        "pfbench - load tester and data checker for pfcache (works with any Redis server)\n"
        "\n"
        "  pfbench bench  [--clients 50] [--requests 200000] [--pipeline 1] [--size 1000]\n"
        "                 [--keys 100000] [--get-ratio 0.9] [--kind text|random]\n"
        "  pfbench fill   [--keys 100000] [--size 1000] [--kind text|random]\n"
        "  pfbench verify [--keys 100000] [--size 1000] [--kind text|random]\n"
        "  common options: --host 127.0.0.1 --port 6379 --password PW --json");
}

}  // namespace

int main(int argc, char** argv) {
    Opt o;
    int i = 1;
    if (argc > 1 && argv[1][0] != '-') o.mode = argv[i++];
    for (; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "pfbench: %s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--host") o.host = val();
        else if (a == "--port" || a == "-p") o.port = std::atoi(val());
        else if (a == "--password") o.password = val();
        else if (a == "--clients" || a == "-c") o.clients = std::max(1, std::atoi(val()));
        else if (a == "--requests" || a == "-n") o.requests = std::max(1LL, std::atoll(val()));
        else if (a == "--pipeline" || a == "-P") o.pipeline = std::max(1, std::atoi(val()));
        else if (a == "--size" || a == "-d") o.size = static_cast<std::size_t>(std::max(1LL, std::atoll(val())));
        else if (a == "--keys") o.keys = std::max(1LL, std::atoll(val()));
        else if (a == "--get-ratio") o.get_ratio = std::atof(val());
        else if (a == "--kind") o.kind = val();
        else if (a == "--json") o.json = true;
        else { std::fprintf(stderr, "pfbench: unknown option %s (try --help)\n", a.c_str()); return 2; }
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    int rc;
    if (o.mode == "bench") rc = run_bench(o);
    else if (o.mode == "fill") rc = run_fill_verify(o, false);
    else if (o.mode == "verify") rc = run_fill_verify(o, true);
    else { usage(); rc = 2; }
    WSACleanup();
    return rc;
}
