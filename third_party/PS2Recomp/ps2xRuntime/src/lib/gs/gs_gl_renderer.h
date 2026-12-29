#pragma once

#include "gs_fast_raster.h"

#include <array>
#include <bitset>
#include <cstdint>
#include <functional>
#include <memory>

// Draws GS primitives with OpenGL 3.3. Buffers the game draws to live in textures; local memory gets them back only
// when something needs them there. Create() runs on the thread that owns the window's context, everything else on
// the GS thread.
class GSGlRenderer
{
public:
    using Pages = std::bitset<GSFast::kPages>;
    // Which of the 32 blocks of every page.
    struct Blocks
    {
        std::array<uint32_t, GSFast::kPages> mask{};
        // Those of a rectangle (inclusive) of a buffer; `whole` leaves out the ones it covers in part.
        static Blocks Of(uint32_t base, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool whole = false);
    };

    // Null (with a line in the log) when the window has no usable context.
    static std::unique_ptr<GSGlRenderer> Create();
    ~GSGlRenderer();

    // `read` hears of every page that local memory gets back.
    void SetMemory(uint8_t *vram);
    void OnReadBack(std::function<void(const Pages &)> read);
    void SetScale(int scale);
    int scale() const;
    // Forgets every buffer; local memory is what counts from here on.
    void Reset();

    // What the next primitives are drawn with. `source` is the decoded texture, or empty when the texture is a buffer
    // drawn before (see SamplesBuffer). `changed` when its texels are not those of the last time.
    void Begin(const GSDrawState &state, const GSFast::Texture &source, uint32_t sourceHeight, bool changed, const uint32_t *clut);
    void Add(const GSVertex *vertices, uint32_t count);
    void AddTriangle(const GSVertex *vertices);
    void Flush();

    // Whether the texture of this state can be taken from a drawn buffer as it is.
    bool SamplesBuffer(const GSDrawState &state) const;
    // Buffers newer than local memory in any of these pages.
    bool Ahead(const Pages &pages) const;
    // Brings those pages up to date in local memory. Any thread may ask while nothing is ahead.
    void ReadBack(const Pages &pages);
    // The same when only some blocks will be read, or when all but some will be kept.
    void ReadBack(const Pages &pages, const Blocks &blocks);
    // Local memory changed other than through here.
    void Written(const Pages &pages);
    // About to be written: `over` blocks completely, of the others in those pages what was drawn is brought back first.
    void Overwrite(const Pages &pages, const Blocks &touched, const Blocks &over);
    void ForgetTextures();

    // A copy of a displayed buffer, for the window to show.
    std::shared_ptr<GSGpuFrame> Capture(uint32_t fbp, uint32_t fbw, uint32_t x, uint32_t y, uint32_t width, uint32_t height);

private:
    GSGlRenderer();
    struct Impl;
    std::unique_ptr<Impl> m;
};
