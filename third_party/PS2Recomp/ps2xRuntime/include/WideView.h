#pragma once

#include <atomic>

// The fights in 16:9: the game's own camera sees more to the sides, and the bars and letters, which it draws for a 4:3
// picture, keep their shape in the middle. Everything else stays 4:3.
namespace WideView
{
    constexpr float kAspect = 16.0f / 9.0f, kOwnAspect = 4.0f / 3.0f;
    inline std::atomic<int> g_blanksSince{1000}; // since a camera like that looked

    inline void blank() { g_blanksSince.fetch_add(1, std::memory_order_relaxed); }
    inline void seen() { g_blanksSince.store(0, std::memory_order_relaxed); }
    inline bool active() { return g_blanksSince.load(std::memory_order_relaxed) < 5; }
}
