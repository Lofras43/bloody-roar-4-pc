#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopMemory;

    class IopThvPool
    {
    public:
        explicit IopThvPool(IopMemory &memory) noexcept;

        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu);

    private:
        IopMemory &m_memory;
        std::unordered_map<uint32_t, std::vector<uint32_t>> m_pools;
    };
}
