#include "GameModule.h"

namespace GameModule
{
    bool separate() { return false; }
    std::filesystem::path file(const std::filesystem::path &) { return {}; }
    bool load(const std::filesystem::path &) { return true; }
}
