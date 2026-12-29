#pragma once

#include <cstdint>

namespace ps2x
{
    // Some games ship their own malloc/sbrk as recompiled code and own every byte between the end of
    // their BSS and the main stack. For those the runtime must not allocate in that range: with this
    // enabled it takes its scratch memory, callback stacks and RPC records from the first megabyte,
    // which belongs to the kernel on hardware and is never touched by the game.
    void setRuntimeUsesKernelMemory(bool enabled);
    [[nodiscard]] bool runtimeUsesKernelMemory();

    constexpr uint32_t kPrivateHeapBase = 0x00010000u;
    constexpr uint32_t kPrivateHeapEnd = 0x00090000u;
    constexpr uint32_t kPrivateStackEnd = 0x000F0000u; // callback stacks: [kPrivateHeapEnd, kPrivateStackEnd)
}
