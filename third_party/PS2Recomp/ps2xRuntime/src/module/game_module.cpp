#include "GameModule.h"

#include "module_key.h"
#include "ps2_runtime.h"

#include <cstring>
#include <iostream>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// The dense function table of SLUS-20795; the module brings one with the same limits.
extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x100008u;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x2f9c0cu;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 517889u;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[517889u] = {};

// What the module calls, in the order of its own list (tools/module_kit.py). An executable has no import library that a
// module could be linked with before knowing how the player will name it.
extern "C" const void *const ps2x_module_imports[];
__asm__(".section .rdata,\"dr\"\n.balign 16\n.globl ps2x_module_imports\nps2x_module_imports:\n"
#include "module_imports.inc"
        ".text\n");

namespace GameModule
{
    namespace
    {
        struct Table // Ps2xModuleTable of ps2xPrepare/kit/module.cpp
        {
            uint32_t base, end, slots;
            PS2Runtime::RecompiledFunction *functions;
        };
    }

    bool separate() { return true; }

    std::filesystem::path file(const std::filesystem::path &game)
    {
        return game / ("programa-" PS2X_MODULE_KEY ".dll");
    }

    bool load(const std::filesystem::path &game)
    {
        const std::filesystem::path path = std::filesystem::absolute(file(game));
        const HMODULE module = LoadLibraryW(path.c_str());
        if (!module)
        {
            std::cerr << "[module] could not be loaded: " << GetLastError() << std::endl;
            return false;
        }
        const auto find = [module](const char *name)
        { return reinterpret_cast<void *>(GetProcAddress(module, name)); };
        const auto *const key = static_cast<const char *>(find("ps2x_module_key"));
        const auto start = reinterpret_cast<void (*)(const void *const *, Table *)>(find("ps2x_module_start"));
        if (!key || !start || std::strcmp(key, PS2X_MODULE_KEY) != 0)
        {
            std::cerr << "[module] it belongs to another version" << std::endl;
            return false;
        }
        Table table{};
        start(ps2x_module_imports, &table);
        if (table.base != g_ps2RecompiledFunctionTableBase || table.end != g_ps2RecompiledFunctionTableEnd || table.slots != g_ps2RecompiledFunctionTableSlotCount)
        {
            std::cerr << "[module] it is of another game" << std::endl;
            return false;
        }
        std::memcpy(g_ps2RecompiledFunctionTable, table.functions, sizeof(g_ps2RecompiledFunctionTable));
        return true;
    }
}
