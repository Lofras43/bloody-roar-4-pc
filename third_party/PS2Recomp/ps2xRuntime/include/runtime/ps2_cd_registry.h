#pragma once

#include <cstdint>
#include <string>

namespace ps2x::detail
{
    // Registers a host file in the runtime CD registry (the one used by the
    // sceCd* stubs) and returns the pseudo-LBN assigned to it. Returns 0 when
    // the file cannot be registered.
    uint32_t registerCdHostFileForService(const std::string &hostPath, uint64_t sizeBytes);
    bool findCdHostFileForService(uint32_t lbn, std::string &hostPath, uint32_t &baseLbn, uint64_t &sizeBytes);
}
