#pragma once

#include "runtime/gs/gs_types.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

// Vector (AVX2) sprite and triangle rasterizer for the CPU backend. It covers 32/24-bit colour buffers with any
// depth format; everything else stays on the scalar path. Textures are sampled from linear copies decoded when a
// primitive is queued, so a primitive may draw into the memory it samples.
namespace GSFast
{
    constexpr uint32_t kPages = 512u;

    struct Texture
    {
        const uint8_t *indices = nullptr; // indexed formats
        const uint32_t *texels = nullptr; // direct colour, already expanded with TEXA
        uint32_t stride = 0;
    };

    // Whether the build and the draw state allow Draw().
    bool Supported(const GSDrawState &state);
    // Whether the primitive reads or writes depth at all.
    bool UsesDepth(const GSDrawState &state);

    // Colour and depth kept outside local memory, row after row, with `scale` pixels per GS pixel each way.
    struct ScaledTarget
    {
        uint32_t *color = nullptr;
        uint32_t *depth = nullptr;
        uint32_t stride = 0, height = 0; // in scaled pixels
        int scale = 1;
    };

    // Rows are shared out in groups of four GS rows, which never split a column of any format.
    constexpr uint32_t kRowGroupShift = 2u;
    struct RowOwner
    {
        uint32_t index = 0, count = 1;
    };

    // Draws the rows of a sprite or triangle that belong to `owner`; returns the pixels tested.
    uint64_t Draw(uint8_t *vram, uint8_t *depthMemory, const GSDrawState &state, const GSVertex *vertices, const Texture &texture, const uint32_t *clut, const RowOwner &owner);
    // The same primitive on a scaled target.
    uint64_t DrawScaled(const ScaledTarget &target, const GSDrawState &state, const GSVertex *vertices, const Texture &texture, const uint32_t *clut, const RowOwner &owner);

    // Copies the owned rows of a 32/24-bit buffer to `out`, opaque, row after row; row 0 is buffer row y0.
    void CopyRows(const uint8_t *vram, uint32_t fbp, uint32_t fbw, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, uint32_t *out, const RowOwner &owner);
    void CopyRows(const ScaledTarget &source, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, uint32_t *out, const RowOwner &owner);

    // Texel rectangle a primitive can sample, after wrapping (inclusive).
    struct TexelBounds
    {
        int u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    };
    TexelBounds SampledTexels(const GSDrawState &state, const GSVertex *vertices);
    // Every texel a state can sample, whatever its primitives.
    TexelBounds AllTexels(const GSDrawState &state);

    // Host->local transfer of `count` pixels along one row; `first` is the index of the first one in `source`
    // (4-bit pixels are packed two to a byte, low half first). False for formats without a table.
    bool UploadRow(uint8_t *vram, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t count, const uint8_t *source, uint32_t first);
    // Bytes per pixel times two, 0 when UploadRow does not know the format.
    uint32_t UploadHalfBytes(uint32_t psm);

    class TextureCache
    {
    public:
        TextureCache();
        // Everything written to a VRAM page from here on makes copies of it stale.
        void PageWritten(uint32_t page) { m_pageVersion[page & (kPages - 1u)] = ++m_version; }
        void Clear();
        bool Full() const { return m_bytes > kMaxBytes; }

        // Finds or makes a copy whose texels inside `bounds` are current; true when Decode has to run first.
        // Batches up to `drawn` are finished: a stale copy a later one samples is left alone and replaced.
        bool Prepare(const GSDrawState &state, const TexelBounds &bounds, uint64_t drawn, Texture &out);
        void Decode(const uint8_t *vram);
        // Records that a primitive of batch `serial` samples the copy last prepared.
        void MarkUsed(uint64_t serial) { m_last->batch = serial; }

    private:
        static constexpr size_t kMaxBytes = 384u << 20u;
        struct Entry
        {
            uint64_t key = 0;
            uint32_t psm = 0, tbp = 0, tbw = 0;
            GSTexaReg texa{};
            uint32_t stride = 0, height = 0;
            uint32_t pageW = 0, pageH = 0, pagesX = 0;
            std::vector<uint8_t> indices;
            std::vector<uint32_t> texels;
            uint64_t batch = 0;
            std::vector<uint64_t> decoded; // two versions per texture page: a base block can straddle VRAM pages
        };
        void DecodePage(Entry &entry, uint32_t page, const uint8_t *vram);

        std::vector<std::unique_ptr<Entry>> m_entries;
        Entry *m_last = nullptr;
        std::vector<uint32_t> m_todo;
        std::vector<std::unique_ptr<Entry>> m_retired;
        std::array<uint64_t, kPages> m_pageVersion{};
        uint64_t m_version = 1;
        size_t m_bytes = 0;
    };
}
