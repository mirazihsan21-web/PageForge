// Telemetry: newline-delimited JSON on stdout (and optionally a recording file).
// The Node bridge forwards each line to the browser dashboard.
#pragma once
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include "vm/pager.hpp"
#include "workloads/workload.hpp"

namespace pf {

// Thread-safe line writer: stdout + optional record file.
class Out {
public:
    static Out& get();
    void open_record(const std::string& path);
    void line(const std::string& json);
    ~Out();

private:
    std::mutex mu_;
    std::FILE* rec_ = nullptr;
};

// Minimal JSON object builder (we only emit numbers, strings, bools, arrays).
class Json {
public:
    Json& num(const char* k, double v);
    Json& integer(const char* k, std::uint64_t v);
    Json& sint(const char* k, std::int64_t v);
    Json& str(const char* k, const std::string& v);
    Json& boolean(const char* k, bool v);
    Json& raw(const char* k, const std::string& json);  // pre-encoded value
    std::string done() const { return "{" + s_ + "}"; }
    static std::string escape(const std::string& v);

private:
    void key(const char* k);
    std::string s_;
};

// Snapshot of process-level counters the OS keeps for us.
struct ProcStats {
    std::uint64_t private_bytes = 0;   // PROCESS_MEMORY_COUNTERS_EX::PrivateUsage
    std::uint64_t working_set = 0;
    std::uint64_t os_page_faults = 0;  // PageFaultCount (all faults the OS saw)
};
ProcStats proc_stats();

// Builds a full "tick" record describing the pager right now.
std::string tick_json(Pager& pager, WorkloadRunner* runner, double t_ms);

// Background thread emitting a tick every `interval_ms`.
class Emitter {
public:
    Emitter(Pager& pager, WorkloadRunner* runner, int interval_ms);
    ~Emitter();
    void stop();

private:
    Pager& pager_;
    WorkloadRunner* runner_;
    int interval_ms_;
    std::atomic<bool> stop_{false};
    std::int64_t t0_;
    std::thread th_;
};

}  // namespace pf
