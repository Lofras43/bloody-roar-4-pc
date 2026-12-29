#pragma once

#include <atomic>
#include <ctime>

namespace ps2x::iop
{
    // Where the date comes from when it must not be the machine's; null otherwise.
    inline std::atomic<void (*)(std::tm &)> g_clock{nullptr};

    inline std::tm readHostClock()
    {
        std::tm out{};
        if (auto *clock = g_clock.load(std::memory_order_acquire))
        {
            clock(out);
            return out;
        }
        const std::time_t now = std::time(nullptr);
#ifdef _WIN32
        localtime_s(&out, &now);
#else
        localtime_r(&now, &out);
#endif
        return out;
    }
}
