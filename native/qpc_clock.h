#pragma once
#include <windows.h>
#include <cstdint>

namespace uecap {
inline uint64_t QpcMicroseconds() {
    static const uint64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return static_cast<uint64_t>(value.QuadPart);
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const auto ticks = static_cast<uint64_t>(now.QuadPart);
    return (ticks / frequency) * 1000000 + (ticks % frequency) * 1000000 / frequency;
}
}
