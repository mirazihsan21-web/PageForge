// pfcache: a Redis-compatible cache server whose values live in PageForge
// memory. When RAM is plentiful it is an ordinary in-memory cache; when RAM
// gets tight it compresses the values nobody is reading instead of throwing
// them away, and only drops least-recently-used keys as a last resort.
//
//   pfcache                         listen on 127.0.0.1:6379
//   pfcache --port 6380 --maxmemory 256mb
//   redis-cli -p 6380 set hello world
//   pfcache service install --port 6380 --maxmemory 256mb   (admin terminal)
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "cache/server.hpp"
#include "common.hpp"
#include <sddl.h>

namespace {

// The running server, for whoever asks it to stop: the Ctrl+C handler or the
// Windows service control handler. stop_requested covers a stop that arrives
// before the server exists.
std::atomic<pf::Server*> g_server{nullptr};
std::atomic<bool> g_stop_requested{false};

void request_stop() {
    g_stop_requested = true;
    if (pf::Server* s = g_server.load()) s->stop();
}

BOOL WINAPI on_ctrl(DWORD) {
    request_stop();
    return TRUE;
}

// "512mb", "2gb", "1048576" -> bytes. False on bad input.
bool parse_size(const char* s, std::size_t& out) {
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || v < 0) return false;
    std::string u(end);
    for (char& c : u) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    double m = 1;
    if (u.empty() || u == "b") m = 1;
    else if (u == "k" || u == "kb") m = 1024.0;
    else if (u == "m" || u == "mb") m = 1024.0 * 1024;
    else if (u == "g" || u == "gb") m = 1024.0 * 1024 * 1024;
    else return false;
    out = static_cast<std::size_t>(v * m);
    return true;
}

void usage() {
    std::puts(
        "pfcache - Redis-compatible cache server with automatic compressed memory (PageForge)\n"
        "\n"
        "Usage: pfcache [options]\n"
        "  --port N            TCP port (default 6379; 0 = any free port)\n"
        "  --bind ADDR         address to listen on (default 127.0.0.1; 0.0.0.0 = all)\n"
        "  --requirepass PW    clients must AUTH with this password\n"
        "  --maxmemory SIZE    never use more than SIZE of RAM in total, e.g. 512mb (default: no limit)\n"
        "  --reserve SIZE      always leave SIZE of RAM free for other programs\n"
        "                      (default: max(512mb, 10% of RAM))\n"
        "  --capacity SIZE     most value data the cache can address (default 2gb, virtual only)\n"
        "  --min-ram SIZE      keep at least SIZE of values uncompressed (default 8mb, or a\n"
        "                      tenth of --maxmemory if that is less)\n"
        "  --no-compress       store evicted pages raw (to measure what compression buys)\n"
        "  --stats MS          print a JSON stats line every MS milliseconds (for the dashboard)\n"
        "  --free-mb N         testing: pretend only N MB of RAM are free\n"
        "  --max-clients N     default 10000\n"
        "  --io MODEL          iocp (default): a few worker threads on an I/O completion port\n"
        "                      serve every client; threads: one thread per client\n"
        "  --io-threads N      IOCP worker threads (default: one per CPU core, 2 to 16)\n"
        "  --log FILE          append messages to FILE instead of the console\n"
        "  --snapshot FILE     keep the data across restarts: load FILE at start, save it\n"
        "                      every --save-every seconds if anything changed, on SAVE,\n"
        "                      and on shutdown (default: no snapshot)\n"
        "  --save-every S      seconds between automatic snapshots (default 300; 0 = only\n"
        "                      on SAVE and shutdown)\n"
        "  --version, --help\n"
        "\n"
        "Run as a Windows service (install/uninstall need an administrator terminal):\n"
        "  pfcache service install [--name NAME] [options]   register; starts with Windows\n"
        "  pfcache service start|stop|status [--name NAME]\n"
        "  pfcache service uninstall [--name NAME]\n"
        "  NAME defaults to pfcache. The options above are saved with the service. It runs\n"
        "  as the low-privilege LocalService account, restarts itself if it crashes, and\n"
        "  logs to %ProgramData%\\PageForge\\NAME.log unless --log is given.\n"
        "\n"
        "Supported commands: GET SET(EX/PX/EXAT/PXAT/NX/XX/KEEPTTL/GET) MGET MSET SETNX SETEX PSETEX\n"
        "GETSET GETDEL DEL UNLINK EXISTS INCR DECR INCRBY DECRBY APPEND STRLEN GETRANGE EXPIRE PEXPIRE\n"
        "EXPIREAT PEXPIREAT TTL PTTL PERSIST TYPE RENAME RENAMENX KEYS SCAN DBSIZE FLUSHDB FLUSHALL\n"
        "INFO CONFIG GET MEMORY USAGE PING ECHO SELECT TIME AUTH HELLO MULTI EXEC DISCARD QUIT SHUTDOWN\n"
        "SAVE LASTSAVE PF.SIMFREE\n"
        "Hashes: HSET HMSET HSETNX HGET HMGET HDEL HEXISTS HLEN HSTRLEN HGETALL HKEYS HVALS HINCRBY\n"
        "HINCRBYFLOAT HSCAN. Protocols: RESP2 and RESP3 (HELLO 3).\n"
        "Values are strings or hashes; lists, sets and sorted sets are not supported.");
}

// "data\\cache.snap" -> "C:\\where\\you\\are\\data\\cache.snap".
std::string full_path(const char* p) {
    if (!*p) return p;
    char buf[MAX_PATH];
    const DWORD n = GetFullPathNameA(p, MAX_PATH, buf, nullptr);
    return n > 0 && n < MAX_PATH ? std::string(buf, n) : std::string(p);
}

// What the command line asked for, before any server exists.
struct Config {
    pf::ServerOptions opt;
    std::string log;                 // empty = console
    std::vector<std::string> args;   // the server options as given (saved into a service)
};

// Parses server options from argv[first..]. Returns -1 when the caller should
// go on, or an exit code (0 after --help/--version, 2 on bad input).
int parse_options(int first, int argc, char** argv, Config& cfg, std::string* name) {
    pf::ServerOptions& opt = cfg.opt;
    for (int i = first; i < argc; ++i) {
        const std::string a = argv[i];
        const int arg_start = i;
        bool bad = false;
        auto val = [&](const char* nm) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "pfcache: %s needs a value\n", nm);
                bad = true;
                return "";
            }
            return argv[++i];
        };
        auto size = [&](const char* nm) -> std::size_t {
            std::size_t v = 0;
            const char* s = val(nm);
            if (!bad && !parse_size(s, v)) {
                std::fprintf(stderr, "pfcache: bad size for %s: %s (use e.g. 512mb, 2gb)\n", nm, s);
                bad = true;
            }
            return v;
        };
        if (a == "--help" || a == "-h") { usage(); return 0; }
        if (a == "--version" || a == "-v") { std::puts("pfcache 1.0.0 (PageForge)"); return 0; }
        if (a == "--name" && name) { *name = val("--name"); if (bad) return 2; continue; }
        if (a == "--port") opt.port = std::atoi(val("--port"));
        else if (a == "--bind") opt.bind = val("--bind");
        else if (a == "--requirepass") opt.password = val("--requirepass");
        else if (a == "--maxmemory") opt.cache.max_memory_bytes = size("--maxmemory");
        else if (a == "--reserve") opt.cache.reserve_bytes = size("--reserve");
        else if (a == "--capacity") opt.cache.capacity_bytes = size("--capacity");
        else if (a == "--min-ram") opt.cache.min_ram_bytes = size("--min-ram");
        else if (a == "--no-compress") opt.cache.compress = false;
        else if (a == "--stats") opt.stats_ms = std::atoi(val("--stats"));
        else if (a == "--free-mb") opt.cache.simulated_free_bytes = static_cast<std::size_t>(std::atoll(val("--free-mb"))) << 20;
        else if (a == "--max-clients") opt.max_clients = std::atoi(val("--max-clients"));
        else if (a == "--log") cfg.log = full_path(val("--log"));
        else if (a == "--snapshot") opt.cache.snapshot_path = full_path(val("--snapshot"));
        else if (a == "--save-every") opt.cache.save_every_s = std::atoi(val("--save-every"));
        else if (a == "--io-threads") opt.io_threads = std::atoi(val("--io-threads"));
        else if (a == "--io") {
            const std::string m = val("--io");
            if (m == "iocp") opt.iocp = true;
            else if (m == "threads") opt.iocp = false;
            else if (!bad) {
                std::fprintf(stderr, "pfcache: --io must be iocp or threads\n");
                return 2;
            }
        }
        else {
            std::fprintf(stderr, "pfcache: unknown option %s (try --help)\n", a.c_str());
            return 2;
        }
        if (bad) return 2;
        for (int k = arg_start; k <= i; ++k) cfg.args.emplace_back(argv[k]);
        // Save paths whole: a service runs in C:\Windows\System32.
        if (a == "--log") cfg.args.back() = cfg.log;
        if (a == "--snapshot") cfg.args.back() = opt.cache.snapshot_path;
    }
    if (opt.port < 0 || opt.port > 65535) {
        std::fprintf(stderr, "pfcache: bad port\n");
        return 2;
    }
    if (opt.cache.capacity_bytes < (16u << 20)) opt.cache.capacity_bytes = 16u << 20;
    if (opt.cache.max_memory_bytes && opt.cache.max_memory_bytes < (16u << 20)) {
        std::fprintf(stderr, "pfcache: --maxmemory must be at least 16mb\n");
        return 2;
    }
    return -1;
}

void log_line(const char* fmt, const char* text) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(stderr, "[%04d-%02d-%02d %02d:%02d:%02d] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::fprintf(stderr, fmt, text);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

// Runs the server until it is stopped, then ends the process. Client threads
// may still be blocked in recv(), so the process ends without waiting for
// them. on_ready/on_done let the service report its state to Windows.
[[noreturn]] void serve(const Config& cfg, void (*on_ready)(), void (*on_done)(int)) {
    const pf::ServerOptions& opt = cfg.opt;
    int rc = 0;
    try {
        pf::Server server(opt);
        g_server = &server;
        if (g_stop_requested) server.stop();
        // Banner: a JSON line for the dashboard, then text for people.
        std::printf("{\"type\":\"cache_start\",\"port\":%d,\"maxmemory\":%zu}\n", opt.port, opt.cache.max_memory_bytes);
        std::fflush(stdout);
        std::string where = opt.bind + ":" + std::to_string(opt.port) +
                            (opt.cache.max_memory_bytes ? "  (maxmemory: set" : "  (maxmemory: free RAM decides") +
                            (opt.iocp ? ", io: iocp)" : ", io: thread per client)");
        log_line("pfcache 1.0.0 ready on %s", where.c_str());
        if (on_ready) on_ready();
        std::string err;
        if (!server.run(err)) {
            log_line("pfcache: %s", err.c_str());
            std::printf("{\"type\":\"cache_error\",\"message\":\"%s\"}\n", err.c_str());
            rc = 1;
        } else {
            std::printf("{\"type\":\"cache_stop\"}\n");
            log_line("pfcache: %s", "stopped");
        }
        g_server = nullptr;
    } catch (const std::exception& e) {
        log_line("pfcache: %s", e.what());
        rc = 1;
    }
    std::fflush(stdout);
    std::fflush(stderr);
    if (on_done) on_done(rc);
    ExitProcess(static_cast<UINT>(rc));
}

// Sends stdout and stderr to a file (appending), for runs with no console.
bool open_log(const std::string& path) {
    if (path.empty()) return true;
    if (!std::freopen(path.c_str(), "a", stderr)) return false;
    std::freopen(path.c_str(), "a", stdout);
    setvbuf(stderr, nullptr, _IONBF, 0);
    return true;
}

// ------------------------------------------------------------ Windows service

std::string g_svc_name = "pfcache";
Config g_svc_cfg;
SERVICE_STATUS_HANDLE g_svc_handle = nullptr;
SERVICE_STATUS g_svc_status{};

void report(DWORD state, DWORD exit_code = 0, DWORD wait_ms = 0) {
    static DWORD checkpoint = 1;
    g_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_status.dwCurrentState = state;
    g_svc_status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    if (exit_code) {
        g_svc_status.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
        g_svc_status.dwServiceSpecificExitCode = exit_code;
    } else {
        g_svc_status.dwWin32ExitCode = NO_ERROR;
    }
    g_svc_status.dwWaitHint = wait_ms;
    g_svc_status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkpoint++;
    if (g_svc_handle) SetServiceStatus(g_svc_handle, &g_svc_status);
}

DWORD WINAPI svc_control(DWORD control, DWORD, void*, void*) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report(SERVICE_STOP_PENDING, 0, 60000);  // may write a snapshot first
            request_stop();
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI svc_main(DWORD, LPSTR*) {
    g_svc_handle = RegisterServiceCtrlHandlerExA(g_svc_name.c_str(), svc_control, nullptr);
    if (!g_svc_handle) return;
    report(SERVICE_START_PENDING, 0, 10000);
    if (!open_log(g_svc_cfg.log)) {
        report(SERVICE_STOPPED, 3);  // cannot write the log file
        return;
    }
    log_line("pfcache: starting as Windows service \"%s\"", g_svc_name.c_str());
    serve(g_svc_cfg, [] { report(SERVICE_RUNNING); }, [](int rc) { report(SERVICE_STOPPED, static_cast<DWORD>(rc)); });
}

std::string win_error(DWORD code) {
    char* msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   code, 0, reinterpret_cast<char*>(&msg), 0, nullptr);
    std::string s = msg ? msg : "unknown error";
    if (msg) LocalFree(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == '.')) s.pop_back();
    return s + " (Windows error " + std::to_string(code) + ")";
}

int fail(const char* what, DWORD code) {
    std::fprintf(stderr, "pfcache: %s: %s\n", what, win_error(code).c_str());
    if (code == ERROR_ACCESS_DENIED)
        std::fprintf(stderr, "pfcache: run this from a terminal opened with \"Run as administrator\"\n");
    if (code == ERROR_SERVICE_DOES_NOT_EXIST)
        std::fprintf(stderr, "pfcache: install it first with: pfcache service install\n");
    return 1;
}

// Quotes one argument so that the C runtime's command-line parser gives it
// back unchanged (backslashes before a quote are doubled, quotes escaped).
std::string quote_arg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
    std::string r = "\"";
    for (std::size_t i = 0;; ++i) {
        std::size_t bs = 0;
        while (i < a.size() && a[i] == '\\') { ++bs; ++i; }
        if (i == a.size()) { r.append(bs * 2, '\\'); break; }
        if (a[i] == '"') { r.append(bs * 2 + 1, '\\'); r += '"'; }
        else { r.append(bs, '\\'); r += a[i]; }
    }
    return r + "\"";
}

bool valid_name(const std::string& n) {
    if (n.empty() || n.size() > 64) return false;
    for (char c : n)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') return false;
    return true;
}

// %ProgramData%\PageForge, created so that the LocalService account (which the
// service runs as) may write its log there and ordinary users may read it.
bool make_log_dir(std::string& dir) {
    char base[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("ProgramData", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    dir = std::string(base) + "\\PageForge";
    PSECURITY_DESCRIPTOR sd = nullptr;
    // Protected DACL: SYSTEM and Administrators full, LocalService modify, Users read.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;LS)(A;OICI;FR;;;BU)", SDDL_REVISION_1, &sd, nullptr))
        return false;
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    bool ok = CreateDirectoryA(dir.c_str(), &sa) != 0;
    if (!ok && GetLastError() == ERROR_ALREADY_EXISTS) ok = SetFileSecurityA(dir.c_str(), DACL_SECURITY_INFORMATION, sd) != 0;
    LocalFree(sd);
    return ok;
}

const char* state_name(DWORD s) {
    switch (s) {
        case SERVICE_STOPPED: return "stopped";
        case SERVICE_START_PENDING: return "starting";
        case SERVICE_STOP_PENDING: return "stopping";
        case SERVICE_RUNNING: return "running";
        default: return "busy";
    }
}

// Waits up to timeout_ms for the service to leave a pending state.
bool wait_state(SC_HANDLE svc, DWORD want, SERVICE_STATUS_PROCESS& st, DWORD timeout_ms = 20000) {
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    DWORD got = 0;
    for (;;) {
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&st), sizeof st, &got)) return false;
        if (st.dwCurrentState == want) return true;
        if (st.dwCurrentState == SERVICE_STOPPED || GetTickCount64() > until) return false;
        Sleep(200);
    }
}

struct ScHandle {
    SC_HANDLE h = nullptr;
    explicit ScHandle(SC_HANDLE x) : h(x) {}
    ~ScHandle() { if (h) CloseServiceHandle(h); }
    ScHandle(const ScHandle&) = delete;
    ScHandle& operator=(const ScHandle&) = delete;
};

int svc_stop(SC_HANDLE svc, bool quiet) {
    SERVICE_STATUS_PROCESS st{};
    DWORD got = 0;
    if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&st), sizeof st, &got))
        return fail("cannot read the service state", GetLastError());
    if (st.dwCurrentState == SERVICE_STOPPED) {
        if (!quiet) std::puts("pfcache: service is already stopped");
        return 0;
    }
    SERVICE_STATUS ss{};
    if (!ControlService(svc, SERVICE_CONTROL_STOP, &ss) && GetLastError() != ERROR_SERVICE_NOT_ACTIVE)
        return fail("cannot stop the service", GetLastError());
    if (!wait_state(svc, SERVICE_STOPPED, st) && st.dwCurrentState != SERVICE_STOPPED) {
        std::fprintf(stderr, "pfcache: the service did not stop within 20 seconds\n");
        return 1;
    }
    std::puts("pfcache: service stopped");
    return 0;
}

int service_command(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "pfcache: service needs one of: install, uninstall, start, stop, status, run\n");
        return 2;
    }
    const std::string cmd = argv[2];
    Config cfg;
    std::string name = "pfcache";
    const int rc = parse_options(3, argc, argv, cfg, &name);
    if (rc >= 0) return rc;
    if (!valid_name(name)) {
        std::fprintf(stderr, "pfcache: bad service name (use letters, digits, - and _)\n");
        return 2;
    }

    if (cmd == "run") {  // started by Windows, not by people
        g_svc_name = name;
        g_svc_cfg = cfg;
        char nm[80];
        std::snprintf(nm, sizeof nm, "%s", name.c_str());
        SERVICE_TABLE_ENTRYA table[] = {{nm, svc_main}, {nullptr, nullptr}};
        if (!StartServiceCtrlDispatcherA(table)) {
            const DWORD e = GetLastError();
            if (e == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
                std::fprintf(stderr, "pfcache: \"service run\" is used by Windows itself. To run in this window, "
                                     "leave out \"service run\"; to use the service: pfcache service start\n");
                return 2;
            }
            return fail("cannot start the service dispatcher", e);
        }
        return 0;
    }

    const bool install = cmd == "install";
    if (!install && !cfg.args.empty()) {
        std::fprintf(stderr, "pfcache: server options go with \"service install\" only\n");
        return 2;
    }
    ScHandle scm(OpenSCManagerA(nullptr, nullptr, install ? SC_MANAGER_CREATE_SERVICE : SC_MANAGER_CONNECT));
    if (!scm.h) return fail("cannot open the Windows service manager", GetLastError());

    if (install) {
        Config saved = cfg;
        if (saved.log.empty()) {
            std::string dir;
            if (!make_log_dir(dir)) return fail("cannot create the log folder", GetLastError());
            saved.log = dir + "\\" + name + ".log";
            saved.args.push_back("--log");
            saved.args.push_back(saved.log);
        }
        char exe[MAX_PATH];
        const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return fail("cannot find pfcache.exe's own path", GetLastError());
        // The LocalService account cannot read files inside a user's own folder.
        char profile[MAX_PATH];
        const DWORD pn = GetEnvironmentVariableA("USERPROFILE", profile, MAX_PATH);
        if (pn > 0 && pn < MAX_PATH && _strnicmp(exe, profile, pn) == 0 && (exe[pn] == '\\' || exe[pn] == 0)) {
            std::fprintf(stderr, "pfcache: %s is inside your user folder, which the service account cannot read.\n"
                                 "pfcache: move the PageForge folder somewhere like C:\\PageForge first\n", exe);
            return 1;
        }
        std::string line = quote_arg(exe) + " service run --name " + name;
        for (const std::string& a : saved.args) line += " " + quote_arg(a);
        const std::string display = "PageForge cache (" + name + ")";
        ScHandle svc(CreateServiceA(scm.h, name.c_str(), display.c_str(), SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                                    SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, line.c_str(), nullptr, nullptr, nullptr,
                                    "NT AUTHORITY\\LocalService", ""));
        if (!svc.h) {
            const DWORD e = GetLastError();
            if (e == ERROR_SERVICE_EXISTS) {
                std::fprintf(stderr, "pfcache: a service named \"%s\" already exists. To change its options: "
                                     "pfcache service uninstall --name %s, then install again\n", name.c_str(), name.c_str());
                return 1;
            }
            return fail("cannot install the service", e);
        }
        char text[] = "Redis-compatible cache that compresses values instead of dropping them when RAM is short.";
        SERVICE_DESCRIPTIONA desc{text};
        ChangeServiceConfig2A(svc.h, SERVICE_CONFIG_DESCRIPTION, &desc);
        // If it crashes or exits with an error: restart after 5 s, 10 s, then 30 s;
        // the count resets after a day without failures.
        SC_ACTION acts[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 10000}, {SC_ACTION_RESTART, 30000}};
        SERVICE_FAILURE_ACTIONSA fa{};
        fa.dwResetPeriod = 24 * 3600;
        fa.cActions = 3;
        fa.lpsaActions = acts;
        ChangeServiceConfig2A(svc.h, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
        SERVICE_FAILURE_ACTIONS_FLAG flag{TRUE};
        ChangeServiceConfig2A(svc.h, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag);
        std::printf("pfcache: installed service \"%s\" (starts with Windows, runs as LocalService)\n"
                    "  port %d, log %s\n"
                    "  start it now with: pfcache service start%s%s\n",
                    name.c_str(), cfg.opt.port, saved.log.c_str(), name == "pfcache" ? "" : " --name ",
                    name == "pfcache" ? "" : name.c_str());
        if (!cfg.opt.password.empty())
            std::puts("  note: the password is saved in the service settings, which other local users can read");
        return 0;
    }

    DWORD access = SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG;
    if (cmd == "start") access |= SERVICE_START;
    else if (cmd == "stop") access |= SERVICE_STOP;
    else if (cmd == "uninstall") access |= SERVICE_STOP | DELETE;
    else if (cmd != "status") {
        std::fprintf(stderr, "pfcache: unknown service command \"%s\"\n", cmd.c_str());
        return 2;
    }
    ScHandle svc(OpenServiceA(scm.h, name.c_str(), access));
    if (!svc.h) return fail(("cannot open service \"" + name + "\"").c_str(), GetLastError());

    if (cmd == "status") {
        SERVICE_STATUS_PROCESS st{};
        DWORD got = 0;
        if (!QueryServiceStatusEx(svc.h, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&st), sizeof st, &got))
            return fail("cannot read the service state", GetLastError());
        std::printf("service %s: %s", name.c_str(), state_name(st.dwCurrentState));
        if (st.dwProcessId) std::printf(" (pid %lu)", static_cast<unsigned long>(st.dwProcessId));
        if (st.dwCurrentState == SERVICE_STOPPED && st.dwWin32ExitCode == ERROR_SERVICE_SPECIFIC_ERROR)
            std::printf(", last run ended with error %lu (see the log)", static_cast<unsigned long>(st.dwServiceSpecificExitCode));
        std::puts("");
        std::vector<BYTE> buf(8192);
        auto* qc = reinterpret_cast<QUERY_SERVICE_CONFIGA*>(buf.data());
        if (QueryServiceConfigA(svc.h, qc, static_cast<DWORD>(buf.size()), &got))
            std::printf("  command: %s\n", qc->lpBinaryPathName);
        return 0;
    }
    if (cmd == "start") {
        if (!StartServiceA(svc.h, 0, nullptr)) {
            const DWORD e = GetLastError();
            if (e == ERROR_SERVICE_ALREADY_RUNNING) { std::puts("pfcache: service is already running"); return 0; }
            return fail("cannot start the service", e);
        }
        SERVICE_STATUS_PROCESS st{};
        if (!wait_state(svc.h, SERVICE_RUNNING, st)) {
            std::fprintf(stderr, "pfcache: the service did not start (state: %s, error %lu); see its log file\n",
                         state_name(st.dwCurrentState), static_cast<unsigned long>(st.dwServiceSpecificExitCode));
            return 1;
        }
        std::printf("pfcache: service running (pid %lu)\n", static_cast<unsigned long>(st.dwProcessId));
        return 0;
    }
    if (cmd == "stop") return svc_stop(svc.h, false);

    // uninstall
    const int s = svc_stop(svc.h, true);
    if (s != 0) return s;
    if (!DeleteService(svc.h)) return fail("cannot remove the service", GetLastError());
    std::printf("pfcache: removed service \"%s\" (its log file is kept)\n", name.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "service") == 0) return service_command(argc, argv);

    Config cfg;
    const int rc = parse_options(1, argc, argv, cfg, nullptr);
    if (rc >= 0) return rc;
    if (!open_log(cfg.log)) {
        std::fprintf(stderr, "pfcache: cannot write log file %s\n", cfg.log.c_str());
        return 1;
    }
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    if (cfg.log.empty()) std::fprintf(stderr, "(Ctrl+C to stop)\n");
    serve(cfg, nullptr, nullptr);
}
