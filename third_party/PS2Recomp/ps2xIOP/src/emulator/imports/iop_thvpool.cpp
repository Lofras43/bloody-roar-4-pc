#include "iop_thvpool.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kPoolHandleSize = 64u;

        unsigned &debugCounter()
        {
            static unsigned counter = 0u;
            return counter;
        }

        void logCall(const char *format, ...)
        {
            unsigned &counter = debugCounter();
            static const bool enabled = std::getenv("PS2X_TRACE_RPC") != nullptr;
            if (!enabled || counter >= 48u)
                return;
            ++counter;
            va_list args;
            va_start(args, format);
            std::vfprintf(stderr, format, args);
            va_end(args);
        }
    }

    IopThvPool::IopThvPool(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    bool IopThvPool::dispatchImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 4: // Create pool
        {
            const uint32_t handle = m_memory.allocate(kPoolHandleSize, 16u);
            if (handle == 0u)
            {
                logCall("[rpc] IOP thvpool create FAILED arg=0x%08x\n", a0);
                setV0(0xFFFFFFFFu);
                return true;
            }
            for (uint32_t offset = 0u; offset < kPoolHandleSize; offset += 4u)
                m_memory.write32(handle + offset, 0u);
            m_pools.emplace(handle, std::vector<uint32_t>{});
            logCall("[rpc] IOP thvpool create arg=0x%08x handle=0x%08x\n", a0, handle);
            setV0(handle);
            return true;
        }
        case 5: // Delete pool
            if (const auto pool = m_pools.find(a0); pool != m_pools.end())
            {
                for (const uint32_t block : pool->second)
                    (void)m_memory.freeAllocation(block);
                m_pools.erase(pool);
            }
            (void)m_memory.freeAllocation(a0);
            logCall("[rpc] IOP thvpool delete handle=0x%08x\n", a0);
            setV0(0u);
            return true;
        case 7: // Alloc
        {
            const uint32_t block = m_memory.allocate(a1, 16u);
            if (block == 0u)
            {
                logCall("[rpc] IOP thvpool alloc handle=0x%08x size=%u FAILED (free=%u)\n",
                        a0, a1, m_memory.maxFreeMemory());
                setV0(0xFFFFFFFFu);
                return true;
            }
            if (const auto pool = m_pools.find(a0); pool != m_pools.end())
                pool->second.push_back(block);
            logCall("[rpc] IOP thvpool alloc handle=0x%08x size=%u ptr=0x%08x\n", a0, a1, block);
            setV0(block);
            return true;
        }
        case 9: // Free
        {
            bool tracked = false;
            if (const auto pool = m_pools.find(a0); pool != m_pools.end())
            {
                auto &blocks = pool->second;
                if (const auto block = std::find(blocks.begin(), blocks.end(), a1); block != blocks.end())
                {
                    blocks.erase(block);
                    tracked = true;
                }
            }
            const bool freed = tracked && m_memory.freeAllocation(a1);
            logCall("[rpc] IOP thvpool free handle=0x%08x ptr=0x%08x ok=%d\n", a0, a1, freed ? 1 : 0);
            setV0(freed ? 0u : 0xFFFFFFFFu);
            return true;
        }
        case 11: // Get stat
        {
            uint32_t used = 0u;
            if (const auto pool = m_pools.find(a0); pool != m_pools.end())
            {
                for (const uint32_t block : pool->second)
                {
                    if (const auto allocation = m_memory.allocationContaining(block))
                        used += allocation->size;
                }
            }
            const uint32_t freeBytes = m_memory.maxFreeMemory();
            m_memory.write32(a1 + 0x00u, used + freeBytes);
            m_memory.write32(a1 + 0x04u, freeBytes);
            m_memory.write32(a1 + 0x08u, used);
            m_memory.write32(a1 + 0x0Cu, freeBytes);
            m_memory.write32(a1 + 0x10u, 0u);
            logCall("[rpc] IOP thvpool stat handle=0x%08x used=%u free=%u\n", a0, used, freeBytes);
            setV0(freeBytes);
            return true;
        }
        default:
            return false;
        }
    }
}
