#include "vm/sys.hpp"

namespace pf {

std::size_t page_size() {
    static const std::size_t ps = [] {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return static_cast<std::size_t>(si.dwPageSize);
    }();
    return ps;
}

namespace sys {

Counters& counters() {
    static Counters c;
    return c;
}

void reset_counters() {
    auto& c = counters();
    c.reserve = 0; c.commit = 0; c.decommit = 0; c.protect = 0;
    c.release = 0; c.sem_wait = 0; c.sem_release = 0;
}

void* reserve(std::size_t bytes) {
    counters().reserve.fetch_add(1, std::memory_order_relaxed);
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
}

bool commit(void* addr, std::size_t bytes, DWORD prot) {
    counters().commit.fetch_add(1, std::memory_order_relaxed);
    return VirtualAlloc(addr, bytes, MEM_COMMIT, prot) != nullptr;
}

bool decommit(void* addr, std::size_t bytes) {
    counters().decommit.fetch_add(1, std::memory_order_relaxed);
    return VirtualFree(addr, bytes, MEM_DECOMMIT) != 0;
}

bool protect(void* addr, std::size_t bytes, DWORD prot) {
    counters().protect.fetch_add(1, std::memory_order_relaxed);
    DWORD old;
    return VirtualProtect(addr, bytes, prot, &old) != 0;
}

bool release(void* addr) {
    counters().release.fetch_add(1, std::memory_order_relaxed);
    return VirtualFree(addr, 0, MEM_RELEASE) != 0;
}

}  // namespace sys
}  // namespace pf
