// Thin, counted wrappers around the Win32 memory system calls PageForge uses.
// Every call is counted so the dashboard can show exactly which system calls
// the pager makes (VirtualAlloc -> NtAllocateVirtualMemory in the kernel, etc).
#pragma once
#include "common.hpp"
#include <atomic>

namespace pf::sys {

struct Counters {
    std::atomic<std::uint64_t> reserve{0};      // VirtualAlloc(MEM_RESERVE)
    std::atomic<std::uint64_t> commit{0};       // VirtualAlloc(MEM_COMMIT)
    std::atomic<std::uint64_t> decommit{0};     // VirtualFree(MEM_DECOMMIT)
    std::atomic<std::uint64_t> protect{0};      // VirtualProtect
    std::atomic<std::uint64_t> release{0};      // VirtualFree(MEM_RELEASE)
    std::atomic<std::uint64_t> sem_wait{0};     // WaitForSingleObject on a semaphore
    std::atomic<std::uint64_t> sem_release{0};  // ReleaseSemaphore
};
Counters& counters();
void reset_counters();

void* reserve(std::size_t bytes);                      // PAGE_NOACCESS reservation
bool commit(void* addr, std::size_t bytes, DWORD prot); // commit (zero-filled by the OS)
bool decommit(void* addr, std::size_t bytes);          // give the physical page back
bool protect(void* addr, std::size_t bytes, DWORD prot);
bool release(void* addr);

}  // namespace pf::sys
