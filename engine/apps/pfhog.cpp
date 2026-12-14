// pfhog: takes real RAM away from the rest of the computer, to test what
// pfcache does under REAL memory pressure (not simulated).
//
//   pfhog 6gb                 grab 6 GB and hold it until Enter / Ctrl+C
//   pfhog 6gb --seconds 30    hold it for 30 seconds
//   pfhog --leave 1gb         grab RAM until only ~1 GB is free
//
// Every page is written, so Windows must give it real memory. (Windows may
// still page some of it out under extreme pressure - that is the point.)
#include "common.hpp"

#include <chrono>
#include <conio.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

volatile bool g_stop = false;
BOOL WINAPI on_ctrl(DWORD) {
    g_stop = true;
    return TRUE;
}

bool parse_size(const char* s, std::size_t& out) {
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || v < 0) return false;
    std::string u(end);
    for (char& c : u) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    double m;
    if (u.empty() || u == "mb" || u == "m") m = 1024.0 * 1024;
    else if (u == "gb" || u == "g") m = 1024.0 * 1024 * 1024;
    else if (u == "kb" || u == "k") m = 1024.0;
    else return false;
    out = static_cast<std::size_t>(v * m);
    return true;
}

std::size_t avail() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    return static_cast<std::size_t>(ms.ullAvailPhys);
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t want = 0, leave = 0;
    int seconds = 0;
    bool json = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            std::puts("pfhog SIZE [--seconds N] [--json]   |   pfhog --leave SIZE [--seconds N]\n"
                      "Holds real RAM so you can watch pfcache react to genuine memory pressure.");
            return 0;
        } else if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
        else if (a == "--leave" && i + 1 < argc) {
            if (!parse_size(argv[++i], leave)) { std::fprintf(stderr, "pfhog: bad size\n"); return 2; }
        } else if (a == "--json") json = true;
        else if (!parse_size(argv[i], want)) { std::fprintf(stderr, "pfhog: bad size %s\n", argv[i]); return 2; }
    }
    if (leave) want = avail() > leave ? avail() - leave : 0;
    if (!want) { std::fprintf(stderr, "pfhog: nothing to take (give a size, e.g. pfhog 4gb)\n"); return 2; }
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    const std::size_t ps = pf::page_size();
    const std::size_t chunk = 64u << 20;
    std::vector<std::pair<void*, std::size_t>> blocks;
    std::size_t got = 0;
    std::fprintf(stderr, "pfhog: free RAM before: %.0f MB, taking %.0f MB...\n", avail() / 1048576.0, want / 1048576.0);
    while (got < want && !g_stop) {
        const std::size_t n = std::min(chunk, want - got);
        void* p = VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) { std::fprintf(stderr, "pfhog: VirtualAlloc failed after %.0f MB (commit limit)\n", got / 1048576.0); break; }
        auto* b = static_cast<unsigned char*>(p);
        for (std::size_t off = 0; off < n; off += ps) b[off] = static_cast<unsigned char>(off >> 12 | 1);  // make it real
        blocks.emplace_back(p, n);
        got += n;
    }
    std::fprintf(stderr, "pfhog: holding %.0f MB; free RAM now %.0f MB. %s\n", got / 1048576.0, avail() / 1048576.0,
                 seconds ? "" : "Press Enter or Ctrl+C to release.");
    if (json) {
        std::printf("{\"type\":\"hog\",\"held\":%zu,\"free\":%zu}\n", got, avail());
        std::fflush(stdout);
    }
    const auto t0 = std::chrono::steady_clock::now();
    while (!g_stop) {
        if (seconds && std::chrono::steady_clock::now() - t0 >= std::chrono::seconds(seconds)) break;
        if (!seconds && _kbhit() && _getch() == '\r') break;
        // Keep touching so Windows sees the memory as in use.
        for (auto& [p, n] : blocks) {
            auto* b = static_cast<volatile unsigned char*>(p);
            for (std::size_t off = 0; off < n; off += 16 * ps) b[off] = b[off] + 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    for (auto& blk : blocks) VirtualFree(blk.first, 0, MEM_RELEASE);
    std::fprintf(stderr, "pfhog: released; free RAM %.0f MB\n", avail() / 1048576.0);
    return 0;
}
