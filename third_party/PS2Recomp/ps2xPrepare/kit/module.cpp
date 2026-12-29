// The module's door: the runner (src/module/game_module.cpp) calls ps2x_module_start once, after loading it.
// Uses the prelude (juego.h) alone; PS2X_MODULE_KEY and PS2X_IMPORT_COUNT come from tools/module_kit.py.
extern "C"
{
    extern const void *ps2x_import[PS2X_IMPORT_COUNT];
    extern void (*__CTOR_LIST__[])();

    __declspec(dllexport) extern const char ps2x_module_key[] = PS2X_MODULE_KEY;

    struct Ps2xModuleTable
    {
        uint32_t base, end, slots;
        PS2Runtime::RecompiledFunction *functions;
    };

    __declspec(dllexport) void ps2x_module_start(const void *const *imports, Ps2xModuleTable *table)
    {
        for (uint32_t i = 0; i < PS2X_IMPORT_COUNT; ++i)
            ps2x_import[i] = imports[i];
        // Fills the function table and tells the runner about the VU1 programs.
        for (void (**build)() = __CTOR_LIST__ + 1; *build; ++build)
            (*build)();
        *table = {g_ps2RecompiledFunctionTableBase, g_ps2RecompiledFunctionTableEnd, g_ps2RecompiledFunctionTableSlotCount, g_ps2RecompiledFunctionTable};
    }

    int DllMainCRTStartup(void *, unsigned long, void *) { return 1; }

    // libstdc++ asks for this one just by including <iostream>.
    __asm__(".globl _ZSt21ios_base_library_initv\n_ZSt21ios_base_library_initv = 0\n");
}
