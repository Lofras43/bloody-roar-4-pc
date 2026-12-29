#include "game_overrides.h"
#include "ps2_runtime.h"
#include "runtime/ps2_private_memory.h"

#include "NetSession.h"
#include "WideView.h"

#include <cmath>
#include <cstring>

namespace
{
    // The game's own function at 0x117090.
    PS2Runtime::RecompiledFunction g_lookThrough = nullptr;

    // The matrices of a camera are about to be worked out. Those of the fights are made for 4:3.
    void lookThrough(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (NetSession::wide())
        {
            uint8_t *const at = rdram + ((GPR_U32(ctx, 4) & 0x1FFFFFFu) + 0x48u);
            float aspect = 0.0f;
            std::memcpy(&aspect, at, sizeof(aspect));
            if (std::fabs(aspect - WideView::kOwnAspect) < 0.001f)
                std::memcpy(at, &WideView::kAspect, sizeof(float));
            WideView::seen();
        }
        g_lookThrough(rdram, ctx, runtime);
    }
}

namespace
{
    void ApplyBloodyRoar4Overrides(PS2Runtime &runtime)
    {
        if (const PS2Runtime::RecompiledFunction own = runtime.lookupFunction(0x00117090u); own != lookThrough)
            g_lookThrough = own;
        runtime.registerFunction(0x00117090u, lookThrough);
        runtime.setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::SkipCallDebug);

        // Bloody Roar 4 runs its own newlib malloc and block heaps over all of its RAM.
        ps2x::setRuntimeUsesKernelMemory(true);

        // Two-instruction libmpeg accessors that the analyzer does not name. The guest versions read
        // decoder state that the host MPEG decoder never fills in, so a movie would never end.
        ps2_game_overrides::bindAddressHandler(runtime, 0x002DBC18u, "sceMpegIsEnd");
        ps2_game_overrides::bindAddressHandler(runtime, 0x002DBC28u, "sceMpegIsRefBuffEmpty");
    }
}

PS2_REGISTER_GAME_OVERRIDE("Bloody Roar 4",
                           "SLUS_207.95",
                           0x00100008u,
                           0u,
                           ApplyBloodyRoar4Overrides);
