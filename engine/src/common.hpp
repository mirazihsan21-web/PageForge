// Shared helpers: Windows headers, page size, high-resolution timing.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace pf {

// x86-64 Windows uses 4 KiB pages. We read it from the OS once anyway.
std::size_t page_size();

// QueryPerformanceCounter-based monotonic clock.
inline std::int64_t qpc_now() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}
inline double qpc_freq() {
    static const double f = [] {
        LARGE_INTEGER v;
        QueryPerformanceFrequency(&v);
        return static_cast<double>(v.QuadPart);
    }();
    return f;
}
inline double qpc_to_us(std::int64_t ticks) { return static_cast<double>(ticks) * 1e6 / qpc_freq(); }
inline double qpc_to_ms(std::int64_t ticks) { return static_cast<double>(ticks) * 1e3 / qpc_freq(); }

}  // namespace pf
