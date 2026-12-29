#include "gs_fast_raster.h"

#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#if defined(__AVX2__)
#include <immintrin.h>
#define GS_FAST_AVX2 1
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define GS_FAST_INLINE __forceinline
#else
#define GS_FAST_INLINE inline __attribute__((always_inline))
#endif

namespace GSFast
{
    namespace
    {
        constexpr uint32_t kVramMask = 0x3FFFFFu;

        bool isIndexed(uint32_t psm)
        {
            return psm == GS_PSM_T8 || psm == GS_PSM_T8H || psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
        }

        bool isDirect(uint32_t psm)
        {
            switch (psm)
            {
            case GS_PSM_CT32:
            case GS_PSM_CT24:
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z32:
            case GS_PSM_Z24:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                return true;
            default:
                return false;
            }
        }

        uint32_t expand16(uint32_t raw, const GSTexaReg &texa)
        {
            const uint32_t r = raw & 31u, g = (raw >> 5u) & 31u, b = (raw >> 10u) & 31u;
            uint32_t a = (raw & 0x8000u) != 0u ? texa.ta1 : texa.ta0;
            if (texa.aem && (raw & 0xFFFFu) == 0u)
                a = 0u;
            return (r << 3u) | (g << 11u) | (b << 19u) | (a << 24u);
        }

        uint32_t expand24(uint32_t raw, const GSTexaReg &texa)
        {
            raw &= 0xFFFFFFu;
            const uint32_t a = (texa.aem && raw == 0u) ? 0u : texa.ta0;
            return raw | (a << 24u);
        }
    }

    bool UsesDepth(const GSDrawState &state)
    {
        const uint32_t ztst = static_cast<uint32_t>((state.context.test >> 17u) & 3u);
        return ztst >= 2u || !state.context.zbuf.zmask;
    }

    bool Supported(const GSDrawState &state)
    {
#if defined(GS_FAST_AVX2)
        const auto &ctx = state.context;
        switch (state.prim.type)
        {
        case GS_PRIM_SPRITE:
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
            break;
        default:
            return false;
        }
        if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24)
            return false;
        if (state.prim.tme && !isIndexed(ctx.tex0.psm) && !isDirect(ctx.tex0.psm))
            return false;
        if (UsesDepth(state) && !GSMem::TargetPixelOffset(ctx.zbuf.psm))
            return false;
        return true;
#else
        (void)state;
        return false;
#endif
    }

    // ---- Texture copies ----------------------------------------------------------------------------

    TextureCache::TextureCache()
    {
        m_pageVersion.fill(1u);
    }

    void TextureCache::Clear()
    {
        m_entries.clear();
        m_retired.clear();
        m_last = nullptr;
        m_todo.clear();
        m_bytes = 0;
    }

    namespace
    {
        struct PageLayout
        {
            uint32_t width = 64u, height = 32u;
            std::vector<uint32_t> offsets; // in bits, for every pixel of a page
        };

        // Filled once per format; the GS thread is the only caller.
        const PageLayout &pageLayout(uint32_t psm)
        {
            static std::array<PageLayout, 64> layouts;
            PageLayout &layout = layouts[psm & 63u];
            if (layout.offsets.empty())
            {
                switch (psm)
                {
                case GS_PSM_T8:
                    layout.width = 128u, layout.height = 64u;
                    break;
                case GS_PSM_T4:
                    layout.width = 128u, layout.height = 128u;
                    break;
                case GS_PSM_CT16:
                case GS_PSM_CT16S:
                case GS_PSM_Z16:
                case GS_PSM_Z16S:
                    layout.width = 64u, layout.height = 64u;
                    break;
                default:
                    break;
                }
                layout.offsets.resize(static_cast<size_t>(layout.width) * layout.height);
                for (uint32_t y = 0; y < layout.height; ++y)
                    for (uint32_t x = 0; x < layout.width; ++x)
                        layout.offsets[static_cast<size_t>(y) * layout.width + x] = GSMem::PageBitOffset(psm, x, y);
            }
            return layout;
        }
    }

    uint32_t UploadHalfBytes(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
            return 8u;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return 6u;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 4u;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            return 2u;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return 1u;
        default:
            return 0u;
        }
    }

    bool UploadRow(uint8_t *vram, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t count, const uint8_t *source, uint32_t first)
    {
        const uint32_t half = UploadHalfBytes(psm);
        if (half == 0u)
            return false;
        const PageLayout &layout = pageLayout(psm);
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw * 64u / layout.width);
        const uint32_t *offsets = layout.offsets.data() + static_cast<size_t>(y % layout.height) * layout.width;
        const uint32_t rowPage = (y / layout.height) * pagesPerRow;
        while (count != 0u)
        {
            const uint32_t inPage = x % layout.width;
            const uint32_t run = std::min(count, layout.width - inPage);
            const uint32_t start = base * 256u + (rowPage + x / layout.width) * 8192u;
            const uint32_t *o = offsets + inPage;
            auto address = [&](uint32_t i)
            { return (start + (o[i] >> 3u)) & kVramMask; };
            switch (half)
            {
            case 8u:
                for (uint32_t i = 0; i < run; ++i)
                    std::memcpy(vram + address(i), source + (first + i) * 4u, 4u);
                break;
            case 6u:
                for (uint32_t i = 0; i < run; ++i)
                    std::memcpy(vram + address(i), source + (first + i) * 3u, 3u);
                break;
            case 4u:
                for (uint32_t i = 0; i < run; ++i)
                    std::memcpy(vram + address(i), source + (first + i) * 2u, 2u);
                break;
            case 2u:
                for (uint32_t i = 0; i < run; ++i)
                    vram[address(i)] = source[first + i];
                break;
            default:
                for (uint32_t i = 0; i < run; ++i)
                {
                    const uint32_t value = (source[(first + i) >> 1u] >> (((first + i) & 1u) * 4u)) & 15u;
                    const uint32_t shift = o[i] & 4u;
                    uint8_t &target = vram[address(i)];
                    target = static_cast<uint8_t>((target & ~(15u << shift)) | (value << shift));
                }
                break;
            }
            x += run;
            first += run;
            count -= run;
        }
        return true;
    }

    namespace
    {
        TexelBounds texelBounds(const GSDrawState &state, const GSVertex *vertices)
        {
        const auto &ctx = state.context;
        const int texW = state.textureWidth, texH = state.textureHeight;
        const uint32_t count = !vertices ? 0u : state.prim.type == GS_PRIM_SPRITE ? 2u : 3u;
        float lo[2] = {1.0e30f, 1.0e30f}, hi[2] = {-1.0e30f, -1.0e30f};
        bool known = vertices != nullptr, positive = false, negative = false;
        for (uint32_t i = 0; i < count; ++i)
        {
            const GSVertex &v = vertices[i];
            float uv[2];
            if (state.prim.fst)
            {
                uv[0] = static_cast<float>(v.u) / 16.0f;
                uv[1] = static_cast<float>(v.v) / 16.0f;
            }
            else
            {
                const float q = state.prim.type == GS_PRIM_SPRITE ? vertices[1].q : v.q;
                positive |= q > 0.0f;
                negative |= !(q > 0.0f);
                uv[0] = v.s / q * static_cast<float>(texW);
                uv[1] = v.t / q * static_cast<float>(texH);
            }
            for (int k = 0; k < 2; ++k)
            {
                if (!(std::fabs(uv[k]) < 1.0e6f))
                    known = false;
                lo[k] = std::min(lo[k], uv[k]);
                hi[k] = std::max(hi[k], uv[k]);
            }
        }
        if (positive && negative)
            known = false;
        auto axis = [&](int k, int size, uint32_t mode, int regionMin, int regionMax, int &out0, int &out1)
        {
            const int a = known ? static_cast<int>(std::floor(lo[k])) - 2 : 0;
            const int b = known ? static_cast<int>(std::floor(hi[k])) + 2 : 0;
            switch (mode)
            {
            case 0: // REPEAT
                if (known && (a & ~(size - 1)) == (b & ~(size - 1)))
                {
                    out0 = a & (size - 1);
                    out1 = b & (size - 1);
                    return;
                }
                out0 = 0;
                out1 = size - 1;
                return;
            case 1: // CLAMP
                out0 = known ? std::clamp(a, 0, size - 1) : 0;
                out1 = known ? std::clamp(b, 0, size - 1) : size - 1;
                return;
            case 2: // REGION_CLAMP
                regionMax = std::max(regionMax, regionMin);
                out0 = known ? std::clamp(a, regionMin, regionMax) : regionMin;
                out1 = known ? std::clamp(b, regionMin, regionMax) : regionMax;
                return;
            default: // REGION_REPEAT
                out0 = regionMax;
                out1 = regionMin | regionMax;
                return;
            }
        };
        const uint64_t clamp = ctx.clamp;
        TexelBounds bounds;
        axis(0, texW, static_cast<uint32_t>(clamp & 3u), static_cast<int>((clamp >> 4) & 0x3FFu), static_cast<int>((clamp >> 14) & 0x3FFu), bounds.u0, bounds.u1);
        axis(1, texH, static_cast<uint32_t>((clamp >> 2) & 3u), static_cast<int>((clamp >> 24) & 0x3FFu), static_cast<int>((clamp >> 34) & 0x3FFu), bounds.v0, bounds.v1);
        return bounds;
        }
    }

    TexelBounds SampledTexels(const GSDrawState &state, const GSVertex *vertices)
    {
        return texelBounds(state, vertices);
    }

    TexelBounds AllTexels(const GSDrawState &state)
    {
        return texelBounds(state, nullptr);
    }

    bool TextureCache::Prepare(const GSDrawState &state, const TexelBounds &bounds, uint64_t drawn, Texture &out)
    {
        const auto &tex = state.context.tex0;
        const uint64_t clamp = state.context.clamp;
        const bool region = ((clamp | (clamp >> 2u)) & 2u) != 0u;
        const uint32_t stride = region ? 1024u : state.textureWidth;
        const uint32_t height = region ? 1024u : state.textureHeight;
        const bool indexed = isIndexed(tex.psm);
        const bool usesTexa = !indexed && tex.psm != GS_PSM_CT32 && tex.psm != GS_PSM_Z32;
        uint64_t key = static_cast<uint64_t>(tex.tbp0) | (static_cast<uint64_t>(tex.tbw) << 14u) | (static_cast<uint64_t>(tex.psm) << 20u) |
                       (static_cast<uint64_t>(stride) << 26u) | (static_cast<uint64_t>(height) << 37u);
        if (usesTexa)
            key ^= (static_cast<uint64_t>(state.texa.ta0) << 48u) ^ (static_cast<uint64_t>(state.texa.ta1) << 56u) ^ (state.texa.aem ? 1ull << 47u : 0u) ^ (1ull << 63u);
        auto matches = [&](const Entry &e)
        {
            return e.key == key && (!usesTexa || (e.texa.ta0 == state.texa.ta0 && e.texa.ta1 == state.texa.ta1 && e.texa.aem == state.texa.aem));
        };
        if (!m_last || !matches(*m_last))
        {
            m_last = nullptr;
            for (size_t i = 0; i < m_entries.size(); ++i)
                if (matches(*m_entries[i]))
                {
                    // Recently used copies stay near the front.
                    if (i > 8u)
                        std::swap(m_entries[i], m_entries[i / 2u]), i /= 2u;
                    m_last = m_entries[i].get();
                    break;
                }
        }
        for (bool replace = false;; replace = true)
        {
        if (replace)
        {
            // Somebody still samples the old texels: they stay as they are, out of reach of later lookups.
            for (std::unique_ptr<Entry> &e : m_entries)
                if (e.get() == m_last)
                {
                    m_retired.push_back(std::move(e));
                    e = std::move(m_entries.back());
                    m_entries.pop_back();
                    break;
                }
            m_last = nullptr;
        }
        if (!m_last)
        {
            std::unique_ptr<Entry> e;
            for (std::unique_ptr<Entry> &old : m_retired)
                if (old->batch <= drawn && old->key == key && old->texa.ta0 == state.texa.ta0 && old->texa.ta1 == state.texa.ta1 && old->texa.aem == state.texa.aem)
                {
                    e = std::move(old);
                    old = std::move(m_retired.back());
                    m_retired.pop_back();
                    break;
                }
            const bool reused = e != nullptr;
            if (!reused)
                e = std::make_unique<Entry>();
            e->key = key;
            e->psm = tex.psm;
            e->tbp = tex.tbp0;
            e->tbw = tex.tbw;
            e->texa = state.texa;
            e->stride = stride;
            e->height = height;
            switch (tex.psm)
            {
            case GS_PSM_T8:
                e->pageW = 128u, e->pageH = 64u;
                break;
            case GS_PSM_T4:
                e->pageW = 128u, e->pageH = 128u;
                break;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                e->pageW = 64u, e->pageH = 64u;
                break;
            default:
                e->pageW = 64u, e->pageH = 32u;
                break;
            }
            e->pagesX = (stride + e->pageW - 1u) / e->pageW;
            const uint32_t pagesY = (height + e->pageH - 1u) / e->pageH;
            const size_t count = static_cast<size_t>(stride) * height;
            // Gathers read whole words, up to seven bytes past the last index.
            if (indexed)
                e->indices.resize(count + 16u);
            else
                e->texels.resize(count + 4u);
            e->decoded.assign(static_cast<size_t>(e->pagesX) * pagesY * 2u, 0u);
            if (!reused)
                m_bytes += indexed ? count : count * 4u;
            m_last = e.get();
            m_entries.push_back(std::move(e));
        }
        Entry &e = *m_last;
        out.indices = indexed ? e.indices.data() : nullptr;
        out.texels = indexed ? nullptr : e.texels.data();
        out.stride = e.stride;

        bool stale = false;
        m_todo.clear();
        const uint32_t u1 = std::min<uint32_t>(static_cast<uint32_t>(bounds.u1), e.stride - 1u);
        const uint32_t v1 = std::min<uint32_t>(static_cast<uint32_t>(bounds.v1), e.height - 1u);
        const uint32_t bwPages = std::max<uint32_t>(1u, (static_cast<uint32_t>(e.tbw) * 64u) / e.pageW);
        for (uint32_t py = static_cast<uint32_t>(bounds.v0) / e.pageH; py <= v1 / e.pageH; ++py)
            for (uint32_t px = static_cast<uint32_t>(bounds.u0) / e.pageW; px <= u1 / e.pageW; ++px)
            {
                const uint32_t page = py * e.pagesX + px;
                const uint32_t vramPage = e.tbp / 32u + py * bwPages + px;
                const uint64_t first = m_pageVersion[vramPage & (kPages - 1u)];
                const uint64_t second = (e.tbp & 31u) != 0u ? m_pageVersion[(vramPage + 1u) & (kPages - 1u)] : 0u;
                if (e.decoded[page * 2u] != first || e.decoded[page * 2u + 1u] != second)
                {
                    m_todo.push_back(page);
                    stale |= e.decoded[page * 2u] != 0u;
                }
            }
        if (stale && e.batch > drawn)
            continue;
        return !m_todo.empty();
        }
    }

    void TextureCache::Decode(const uint8_t *vram)
    {
        for (uint32_t page : m_todo)
            DecodePage(*m_last, page, vram);
        m_todo.clear();
    }

    void TextureCache::DecodePage(Entry &e, uint32_t page, const uint8_t *vram)
    {
        const std::vector<uint32_t> &table = pageLayout(e.psm).offsets;
        const uint32_t px = page % e.pagesX, py = page / e.pagesX;
        const uint32_t bwPages = std::max<uint32_t>(1u, (e.tbw * 64u) / e.pageW);
        const uint32_t vramPage = e.tbp / 32u + py * bwPages + px;
        const uint32_t base = e.tbp * 256u + (py * bwPages + px) * 8192u;
        const uint32_t x0 = px * e.pageW, y0 = py * e.pageH;
        const uint32_t w = std::min(e.pageW, e.stride - x0), h = std::min(e.pageH, e.height - y0);
        for (uint32_t y = 0; y < h; ++y)
        {
            const uint32_t *offsets = table.data() + static_cast<size_t>(y) * e.pageW;
            const size_t row = static_cast<size_t>(y0 + y) * e.stride + x0;
            auto address = [&](uint32_t x)
            { return (base + (offsets[x] >> 3u)) & kVramMask; };
            switch (e.psm)
            {
            case GS_PSM_T8:
            case GS_PSM_T8H:
            {
                uint8_t *dst = e.indices.data() + row;
                for (uint32_t x = 0; x < w; ++x)
                    dst[x] = vram[address(x)];
                break;
            }
            case GS_PSM_T4:
            case GS_PSM_T4HL:
            case GS_PSM_T4HH:
            {
                uint8_t *dst = e.indices.data() + row;
                for (uint32_t x = 0; x < w; ++x)
                    dst[x] = static_cast<uint8_t>((vram[address(x)] >> (offsets[x] & 4u)) & 15u);
                break;
            }
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
            {
                uint32_t *dst = e.texels.data() + row;
                for (uint32_t x = 0; x < w; ++x)
                {
                    uint16_t raw;
                    std::memcpy(&raw, vram + address(x), sizeof(raw));
                    dst[x] = expand16(raw, e.texa);
                }
                break;
            }
            default:
            {
                uint32_t *dst = e.texels.data() + row;
                const bool rgb24 = e.psm == GS_PSM_CT24 || e.psm == GS_PSM_Z24;
                for (uint32_t x = 0; x < w; ++x)
                {
                    uint32_t raw;
                    std::memcpy(&raw, vram + address(x), sizeof(raw));
                    dst[x] = rgb24 ? expand24(raw, e.texa) : raw;
                }
                break;
            }
            }
        }
        e.decoded[page * 2u] = m_pageVersion[vramPage & (kPages - 1u)];
        e.decoded[page * 2u + 1u] = (e.tbp & 31u) != 0u ? m_pageVersion[(vramPage + 1u) & (kPages - 1u)] : 0u;
    }

    // ---- Drawing -----------------------------------------------------------------------------------

#if defined(GS_FAST_AVX2)
    namespace
    {
        // Value at the primitive's origin vertex and change per pixel.
        struct Plane
        {
            double base = 0.0, dx = 0.0, dy = 0.0;
        };

        enum class DepthKind : uint8_t
        {
            None,
            Z32,
            Z24,
            Z16,
        };

        struct Setup
        {
            const GSDrawState *state = nullptr;
            const GSContext *ctx = nullptr;
            uint8_t *vram = nullptr;
            uint8_t *depthMemory = nullptr; // local memory, or something of its own
            Texture texture;
            const uint32_t *clut = nullptr;
            double originX = 0.0, originY = 0.0;
            Plane s, t, q, z, fog, color[4];
            bool affine = true;
            bool flatColor = true;
            uint32_t rgba = 0;
            uint32_t fbp = 0, fbw = 1, zbp = 0;
            DepthKind depth = DepthKind::None;
            GSMem::PixelOffsetFn depthOffset = nullptr;
            uint32_t ztst = 1;
            bool zwrite = false;
            bool alphaTest = false;
            bool date = false, datm = false;
            uint32_t frameMask = 0xFFFFFFFFu; // colour bits that may change
            const ScaledTarget *scaled = nullptr;
        };

        // A 64-byte column holds two rows of eight 32-bit pixels: qwords 0,2,4,6 are one row, 1,3,5,7 the other.
        // Sixteen-bit targets put two groups of eight pixels in the halves of the same words.
        GS_FAST_INLINE __m256i loadRow(const uint8_t *column, uint32_t odd)
        {
            const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(column));
            const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(column + 32));
            const __m256i r = odd ? _mm256_unpackhi_epi64(a, b) : _mm256_unpacklo_epi64(a, b);
            return _mm256_permute4x64_epi64(r, _MM_SHUFFLE(3, 1, 2, 0));
        }

        GS_FAST_INLINE void storeRow(uint8_t *column, uint32_t odd, __m256i r)
        {
            __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(column));
            __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(column + 32));
            const __m256i lo = _mm256_permute4x64_epi64(r, _MM_SHUFFLE(1, 1, 0, 0));
            const __m256i hi = _mm256_permute4x64_epi64(r, _MM_SHUFFLE(3, 3, 2, 2));
            if (odd)
            {
                a = _mm256_blend_epi32(a, lo, 0xCC);
                b = _mm256_blend_epi32(b, hi, 0xCC);
            }
            else
            {
                a = _mm256_blend_epi32(a, lo, 0x33);
                b = _mm256_blend_epi32(b, hi, 0x33);
            }
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(column), a);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(column + 32), b);
        }

        GS_FAST_INLINE __m256i wrap(__m256i c, uint32_t mode, __m256i sizeMask, __m256i regionMin, __m256i regionMax)
        {
            switch (mode)
            {
            case 0:
                return _mm256_and_si256(c, sizeMask);
            case 1:
                return _mm256_min_epi32(_mm256_max_epi32(c, _mm256_setzero_si256()), sizeMask);
            case 2:
                return _mm256_min_epi32(_mm256_max_epi32(c, regionMin), regionMax);
            default:
                return _mm256_or_si256(_mm256_and_si256(c, regionMin), regionMax);
            }
        }

        template <bool Indexed>
        GS_FAST_INLINE __m256i fetch(const Setup &p, __m256i address)
        {
            if constexpr (Indexed)
            {
                const __m256i index = _mm256_and_si256(_mm256_i32gather_epi32(reinterpret_cast<const int *>(p.texture.indices), address, 1), _mm256_set1_epi32(0xFF));
                return _mm256_i32gather_epi32(reinterpret_cast<const int *>(p.clut), index, 4);
            }
            else
            {
                return _mm256_i32gather_epi32(reinterpret_cast<const int *>(p.texture.texels), address, 4);
            }
        }

        // Two horizontally adjacent texels; the common case reads both indices with one gather.
        template <bool Indexed>
        GS_FAST_INLINE void fetchPair(const Setup &p, __m256i row, __m256i u0, __m256i u1, bool adjacent, __m256i &c0, __m256i &c1)
        {
            if constexpr (Indexed)
            {
                if (adjacent)
                {
                    const __m256i raw = _mm256_i32gather_epi32(reinterpret_cast<const int *>(p.texture.indices), _mm256_add_epi32(row, u0), 1);
                    const __m256i low = _mm256_set1_epi32(0xFF);
                    c0 = _mm256_i32gather_epi32(reinterpret_cast<const int *>(p.clut), _mm256_and_si256(raw, low), 4);
                    c1 = _mm256_i32gather_epi32(reinterpret_cast<const int *>(p.clut), _mm256_and_si256(_mm256_srli_epi32(raw, 8), low), 4);
                    return;
                }
            }
            c0 = fetch<Indexed>(p, _mm256_add_epi32(row, u0));
            c1 = fetch<Indexed>(p, _mm256_add_epi32(row, u1));
        }

        // a + (b - a) * f / 16 per 16-bit lane.
        GS_FAST_INLINE __m256i lerp16(__m256i a, __m256i b, __m256i f)
        {
            return _mm256_add_epi16(a, _mm256_srai_epi16(_mm256_mullo_epi16(_mm256_sub_epi16(b, a), f), 4));
        }

        template <bool Textured, bool Indexed, bool Linear>
        void drawSpan(const Setup &p, int y, int x0, int x1)
        {
            const GSDrawState &state = *p.state;
            const GSContext &ctx = *p.ctx;
            const __m256i low8 = _mm256_set1_epi32(0x00FF00FF);
            const __m256i zero = _mm256_setzero_si256();
            const __m256 lanes = _mm256_setr_ps(0, 1, 2, 3, 4, 5, 6, 7);
            const int startX = x0 & ~7;
            const double dyOrigin = static_cast<double>(y) - p.originY;
            const double dxOrigin = static_cast<double>(startX) - p.originX;
            auto rowBase = [&](const Plane &plane)
            { return plane.base + plane.dx * dxOrigin + plane.dy * dyOrigin; };
            auto rowPs = [&](const Plane &plane)
            { return _mm256_set1_ps(static_cast<float>(rowBase(plane))); };
            auto dxPs = [](const Plane &plane)
            { return _mm256_set1_ps(static_cast<float>(plane.dx)); };

            // Texture coordinates run in 1/256 texel so that exact positions survive the float arithmetic.
            const __m256 sBase = Textured ? rowPs(p.s) : _mm256_setzero_ps(), sDx = dxPs(p.s);
            const __m256 tBase = Textured ? rowPs(p.t) : _mm256_setzero_ps(), tDx = dxPs(p.t);
            const __m256 qBase = Textured ? rowPs(p.q) : _mm256_setzero_ps(), qDx = dxPs(p.q);
            const __m256 fogBase = rowPs(p.fog), fogDx = dxPs(p.fog);
            __m256 colorBase[4], colorDx[4];
            if (!p.flatColor)
                for (int c = 0; c < 4; ++c)
                {
                    colorBase[c] = _mm256_add_ps(rowPs(p.color[c]), _mm256_set1_ps(1.0f / 64.0f));
                    colorDx[c] = dxPs(p.color[c]);
                }
            const double zBase = rowBase(p.z);
            const __m256d zDx = _mm256_set1_pd(p.z.dx);
            const double zMax = p.depth == DepthKind::Z16 ? 65535.0 : p.depth == DepthKind::Z24 ? 16777215.0 : 4294967295.0;

            const uint32_t wrapU = static_cast<uint32_t>(ctx.clamp & 3u), wrapV = static_cast<uint32_t>((ctx.clamp >> 2) & 3u);
            const __m256i sizeU = _mm256_set1_epi32(state.textureWidth - 1), sizeV = _mm256_set1_epi32(state.textureHeight - 1);
            const __m256i minU = _mm256_set1_epi32(static_cast<int>((ctx.clamp >> 4) & 0x3FFu)), maxU = _mm256_set1_epi32(static_cast<int>((ctx.clamp >> 14) & 0x3FFu));
            const __m256i minV = _mm256_set1_epi32(static_cast<int>((ctx.clamp >> 24) & 0x3FFu)), maxV = _mm256_set1_epi32(static_cast<int>((ctx.clamp >> 34) & 0x3FFu));
            const __m256i stride = _mm256_set1_epi32(static_cast<int>(p.texture.stride));

            const __m256i flatRgba = _mm256_set1_epi32(static_cast<int>(p.rgba));
            const uint32_t rowOdd = static_cast<uint32_t>(y) & 1u;
            const uint32_t evenY = static_cast<uint32_t>(y) & ~1u;

            for (int x = startX; x <= x1; x += 8)
            {
                const __m256i column = _mm256_add_epi32(_mm256_set1_epi32(x), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
                __m256i live = _mm256_andnot_si256(_mm256_cmpgt_epi32(_mm256_set1_epi32(x0), column),
                                                   _mm256_cmpgt_epi32(_mm256_set1_epi32(x1 + 1), column));
                const __m256 xf = _mm256_add_ps(_mm256_set1_ps(static_cast<float>(x - startX)), lanes);

                // Depth test first: it needs nothing else and most hidden pixels stop here.
                uint8_t *depthColumn = nullptr;
                __m256i depthRaw = zero, sourceZ = zero;
                uint32_t depthShift = 0u;
                if (p.depth != DepthKind::None)
                {
                    if (p.scaled)
                    {
                        depthColumn = reinterpret_cast<uint8_t *>(p.scaled->depth + static_cast<size_t>(y) * p.scaled->stride + static_cast<size_t>(x));
                        depthRaw = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(depthColumn));
                    }
                    else
                    {
                    const uint32_t alignX = p.depth == DepthKind::Z16 ? static_cast<uint32_t>(x) & ~15u : static_cast<uint32_t>(x);
                    depthShift = p.depth == DepthKind::Z16 ? (static_cast<uint32_t>(x) & 8u) << 1u : 0u;
                    depthColumn = p.depthMemory + (p.depthOffset(p.zbp, p.fbw, alignX, evenY) & ~63u);
                    depthRaw = loadRow(depthColumn, rowOdd);
                    }
                    const __m256d zAt = _mm256_set1_pd(zBase + p.z.dx * static_cast<double>(x - startX));
                    const __m256d limit = _mm256_set1_pd(zMax), none = _mm256_setzero_pd();
                    auto toU32 = [&](__m256d v)
                    {
                        v = _mm256_min_pd(_mm256_max_pd(v, none), limit);
                        // 2^52 bias: the low word of the double is the rounded integer.
                        return _mm256_castpd_si256(_mm256_add_pd(v, _mm256_set1_pd(4503599627370496.0)));
                    };
                    const __m256i z0 = toU32(_mm256_fmadd_pd(zDx, _mm256_setr_pd(0, 1, 2, 3), zAt));
                    const __m256i z1 = toU32(_mm256_fmadd_pd(zDx, _mm256_setr_pd(4, 5, 6, 7), zAt));
                    const __m256i pack = _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(z0), _mm256_castsi256_ps(z1), _MM_SHUFFLE(2, 0, 2, 0)));
                    sourceZ = _mm256_permute4x64_epi64(pack, _MM_SHUFFLE(3, 1, 2, 0));
                    if (p.ztst >= 2u)
                    {
                        __m256i stored = depthRaw;
                        if (p.depth == DepthKind::Z16)
                            stored = _mm256_and_si256(_mm256_srl_epi32(stored, _mm_cvtsi32_si128(static_cast<int>(depthShift))), _mm256_set1_epi32(0xFFFF));
                        else if (p.depth == DepthKind::Z24)
                            stored = _mm256_and_si256(stored, _mm256_set1_epi32(0xFFFFFF));
                        const __m256i top = _mm256_max_epu32(sourceZ, stored);
                        if (p.ztst == 2u)
                            live = _mm256_and_si256(live, _mm256_cmpeq_epi32(top, sourceZ));
                        else
                            live = _mm256_andnot_si256(_mm256_cmpeq_epi32(top, stored), live);
                    }
                }
                if (_mm256_testz_si256(live, live))
                    continue;

                // The offset is linear in its tables, so one lookup per eight pixels is enough.
                uint8_t *frameColumn = p.scaled ? reinterpret_cast<uint8_t *>(p.scaled->color + static_cast<size_t>(y) * p.scaled->stride + static_cast<size_t>(x))
                                                : p.vram + (GSMem::TargetOffset<GSMem::C32>(p.fbp, p.fbw, static_cast<uint32_t>(x), evenY) & ~63u);
                const __m256i dest = p.scaled ? _mm256_loadu_si256(reinterpret_cast<const __m256i *>(frameColumn)) : loadRow(frameColumn, rowOdd);
                if (p.date)
                {
                    const __m256i set = _mm256_srai_epi32(dest, 31);
                    live = p.datm ? _mm256_and_si256(live, set) : _mm256_andnot_si256(set, live);
                }

                // Shaded colour, as 16-bit lanes: rb holds R and B, ga holds G and A.
                __m256i rb, ga;
                if (p.flatColor)
                {
                    rb = _mm256_and_si256(flatRgba, low8);
                    ga = _mm256_and_si256(_mm256_srli_epi32(flatRgba, 8), low8);
                }
                else
                {
                    auto channel = [&](int c)
                    { return _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_fmadd_ps(xf, colorDx[c], colorBase[c]), _mm256_setzero_ps()), _mm256_set1_ps(255.0f))); };
                    rb = _mm256_or_si256(channel(0), _mm256_slli_epi32(channel(2), 16));
                    ga = _mm256_or_si256(channel(1), _mm256_slli_epi32(channel(3), 16));
                }

                if constexpr (Textured)
                {
                    __m256 uf = _mm256_fmadd_ps(xf, sDx, sBase), vf = _mm256_fmadd_ps(xf, tDx, tBase);
                    if (!p.affine)
                    {
                        const __m256 inverse = _mm256_div_ps(_mm256_set1_ps(1.0f), _mm256_fmadd_ps(xf, qDx, qBase));
                        uf = _mm256_mul_ps(uf, inverse);
                        vf = _mm256_mul_ps(vf, inverse);
                    }
                    __m256i u = _mm256_cvtps_epi32(uf), v = _mm256_cvtps_epi32(vf);
                    __m256i texel;
                    __m256i trb, tga;
                    if constexpr (Linear)
                    {
                        const __m256i half = _mm256_set1_epi32(128);
                        u = _mm256_sub_epi32(u, half);
                        v = _mm256_sub_epi32(v, half);
                        const __m256i cu = _mm256_srai_epi32(u, 8), cv = _mm256_srai_epi32(v, 8);
                        const __m256i one = _mm256_set1_epi32(1);
                        const __m256i u0 = wrap(cu, wrapU, sizeU, minU, maxU), u1 = wrap(_mm256_add_epi32(cu, one), wrapU, sizeU, minU, maxU);
                        const __m256i v0 = wrap(cv, wrapV, sizeV, minV, maxV), v1 = wrap(_mm256_add_epi32(cv, one), wrapV, sizeV, minV, maxV);
                        const bool adjacent = _mm256_movemask_epi8(_mm256_cmpeq_epi32(u1, _mm256_add_epi32(u0, one))) == -1;
                        __m256i c00, c10, c01, c11;
                        fetchPair<Indexed>(p, _mm256_mullo_epi32(v0, stride), u0, u1, adjacent, c00, c10);
                        fetchPair<Indexed>(p, _mm256_mullo_epi32(v1, stride), u0, u1, adjacent, c01, c11);
                        const __m256i weight = _mm256_set1_epi32(15);
                        __m256i fu = _mm256_and_si256(_mm256_srli_epi32(u, 4), weight), fv = _mm256_and_si256(_mm256_srli_epi32(v, 4), weight);
                        fu = _mm256_or_si256(fu, _mm256_slli_epi32(fu, 16));
                        fv = _mm256_or_si256(fv, _mm256_slli_epi32(fv, 16));
                        auto evens = [&](__m256i c) { return _mm256_and_si256(c, low8); };
                        auto odds = [&](__m256i c) { return _mm256_and_si256(_mm256_srli_epi32(c, 8), low8); };
                        trb = lerp16(lerp16(evens(c00), evens(c10), fu), lerp16(evens(c01), evens(c11), fu), fv);
                        tga = lerp16(lerp16(odds(c00), odds(c10), fu), lerp16(odds(c01), odds(c11), fu), fv);
                    }
                    else
                    {
                        const __m256i cu = wrap(_mm256_srai_epi32(u, 8), wrapU, sizeU, minU, maxU);
                        const __m256i cv = wrap(_mm256_srai_epi32(v, 8), wrapV, sizeV, minV, maxV);
                        texel = fetch<Indexed>(p, _mm256_add_epi32(_mm256_mullo_epi32(cv, stride), cu));
                        trb = _mm256_and_si256(texel, low8);
                        tga = _mm256_and_si256(_mm256_srli_epi32(texel, 8), low8);
                    }

                    const __m256i max8 = _mm256_set1_epi16(255);
                    const bool tcc = ctx.tex0.tcc != 0u;
                    auto modulate = [&](__m256i t, __m256i f)
                    { return _mm256_min_epu16(_mm256_srli_epi16(_mm256_mullo_epi16(t, f), 7), max8); };
                    const __m256i shadeGa = ga;
                    switch (ctx.tex0.tfx)
                    {
                    case 0: // MODULATE
                        rb = modulate(trb, rb);
                        ga = modulate(tga, ga);
                        break;
                    case 2: // HIGHLIGHT
                    case 3: // HIGHLIGHT2
                    {
                        const __m256i alpha = _mm256_srli_epi32(shadeGa, 16);
                        const __m256i both = _mm256_or_si256(alpha, _mm256_slli_epi32(alpha, 16));
                        rb = _mm256_min_epu16(_mm256_add_epi16(modulate(trb, rb), both), max8);
                        __m256i green = _mm256_min_epu16(_mm256_add_epi16(modulate(tga, ga), both), max8);
                        __m256i a = ctx.tex0.tfx == 2u ? _mm256_min_epu16(_mm256_add_epi16(tga, both), max8) : tga;
                        ga = _mm256_blend_epi16(green, a, 0xAA);
                        break;
                    }
                    default: // DECAL
                        rb = trb;
                        ga = tga;
                        break;
                    }
                    if (!tcc)
                        ga = _mm256_blend_epi16(ga, shadeGa, 0xAA);
                }

                // Alpha test: which of colour, alpha and depth survive.
                const __m256i alpha32 = _mm256_srli_epi32(ga, 16);
                __m256i colorBits = _mm256_and_si256(live, _mm256_set1_epi32(static_cast<int>(p.frameMask)));
                __m256i depthLanes = live;
                if (p.alphaTest)
                {
                    const __m256i ref = _mm256_set1_epi32(static_cast<int>((ctx.test >> 4u) & 0xFFu));
                    __m256i pass;
                    switch ((ctx.test >> 1u) & 7u)
                    {
                    case 0:
                        pass = zero;
                        break;
                    case 2:
                        pass = _mm256_cmpgt_epi32(ref, alpha32);
                        break;
                    case 3:
                        pass = _mm256_xor_si256(_mm256_cmpgt_epi32(alpha32, ref), _mm256_set1_epi32(-1));
                        break;
                    case 4:
                        pass = _mm256_cmpeq_epi32(alpha32, ref);
                        break;
                    case 5:
                        pass = _mm256_xor_si256(_mm256_cmpgt_epi32(ref, alpha32), _mm256_set1_epi32(-1));
                        break;
                    case 6:
                        pass = _mm256_cmpgt_epi32(alpha32, ref);
                        break;
                    case 7:
                        pass = _mm256_xor_si256(_mm256_cmpeq_epi32(alpha32, ref), _mm256_set1_epi32(-1));
                        break;
                    default:
                        pass = _mm256_set1_epi32(-1);
                        break;
                    }
                    switch ((ctx.test >> 12u) & 3u)
                    {
                    case 0: // KEEP
                        colorBits = _mm256_and_si256(colorBits, pass);
                        depthLanes = _mm256_and_si256(depthLanes, pass);
                        break;
                    case 1: // FB_ONLY
                        depthLanes = _mm256_and_si256(depthLanes, pass);
                        break;
                    case 2: // ZB_ONLY
                        colorBits = _mm256_and_si256(colorBits, pass);
                        break;
                    default: // RGB_ONLY
                        depthLanes = _mm256_and_si256(depthLanes, pass);
                        colorBits = _mm256_and_si256(colorBits, _mm256_or_si256(pass, _mm256_set1_epi32(0x00FFFFFF)));
                        break;
                    }
                }

                if (p.zwrite)
                {
                    __m256i bits = depthLanes, value = sourceZ;
                    if (p.depth == DepthKind::Z16)
                    {
                        const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(depthShift));
                        bits = _mm256_and_si256(bits, _mm256_set1_epi32(static_cast<int>(0xFFFFu << depthShift)));
                        value = _mm256_sll_epi32(value, shift);
                    }
                    else if (p.depth == DepthKind::Z24)
                    {
                        bits = _mm256_and_si256(bits, _mm256_set1_epi32(0xFFFFFF));
                    }
                    const __m256i merged = _mm256_or_si256(_mm256_andnot_si256(bits, depthRaw), _mm256_and_si256(value, bits));
                    if (p.scaled)
                        _mm256_storeu_si256(reinterpret_cast<__m256i *>(depthColumn), merged);
                    else
                        storeRow(depthColumn, rowOdd, merged);
                }
                if (_mm256_testz_si256(colorBits, colorBits))
                    continue;

                if (state.prim.fge)
                {
                    const __m256i f = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_fmadd_ps(xf, fogDx, fogBase), _mm256_setzero_ps()), _mm256_set1_ps(255.0f)));
                    const __m256i f2 = _mm256_or_si256(f, _mm256_slli_epi32(f, 16));
                    const __m256i inverse = _mm256_sub_epi16(_mm256_set1_epi16(255), f2);
                    auto blendFog = [&](__m256i c, uint32_t fogColor)
                    { return _mm256_add_epi16(_mm256_srli_epi16(_mm256_mullo_epi16(c, f2), 8),
                                              _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_set1_epi32(static_cast<int>(fogColor)), inverse), 8)); };
                    rb = blendFog(rb, static_cast<uint32_t>(state.fogR) | (static_cast<uint32_t>(state.fogB) << 16u));
                    ga = _mm256_blend_epi16(blendFog(ga, state.fogG), ga, 0xAA);
                }

                if (state.prim.abe)
                {
                    const __m256i drb = _mm256_and_si256(dest, low8);
                    const __m256i dga = _mm256_and_si256(_mm256_srli_epi32(dest, 8), low8);
                    const uint32_t reg = static_cast<uint32_t>(ctx.alpha);
                    const uint32_t csel = (reg >> 4u) & 3u;
                    __m256i c = csel == 0u   ? alpha32
                                : csel == 1u ? (ctx.frame.psm == GS_PSM_CT24 ? _mm256_set1_epi32(0x80) : _mm256_srli_epi32(dest, 24))
                                             : _mm256_set1_epi32(static_cast<int>((ctx.alpha >> 32u) & 0xFFu));
                    c = _mm256_slli_epi16(_mm256_or_si256(c, _mm256_slli_epi32(c, 16)), 7);
                    auto pick = [&](uint32_t sel, __m256i s, __m256i d)
                    { return sel == 0u ? s : sel == 1u ? d : zero; };
                    auto blend = [&](__m256i s, __m256i d)
                    {
                        const __m256i diff = _mm256_sub_epi16(pick(reg & 3u, s, d), pick((reg >> 2u) & 3u, s, d));
                        // (diff * 4) * (C * 128) >> 16 is diff * C >> 7.
                        return _mm256_add_epi16(_mm256_mulhi_epi16(_mm256_slli_epi16(diff, 2), c), pick((reg >> 6u) & 3u, s, d));
                    };
                    __m256i brb = blend(rb, drb), bg = blend(ga, dga);
                    if (state.pabe)
                    {
                        const __m256i on = _mm256_cmpgt_epi32(alpha32, _mm256_set1_epi32(127));
                        brb = _mm256_blendv_epi8(rb, brb, on);
                        bg = _mm256_blendv_epi8(ga, bg, on);
                    }
                    rb = brb;
                    ga = _mm256_blend_epi16(bg, ga, 0xAA);
                    if ((state.colclamp & 1u) != 0u)
                    {
                        const __m256i max8 = _mm256_set1_epi16(255);
                        rb = _mm256_min_epi16(_mm256_max_epi16(rb, zero), max8);
                        ga = _mm256_min_epi16(_mm256_max_epi16(ga, zero), max8);
                    }
                    else
                    {
                        rb = _mm256_and_si256(rb, low8);
                        ga = _mm256_and_si256(ga, low8);
                    }
                }

                __m256i pixel = _mm256_or_si256(rb, _mm256_slli_epi32(ga, 8));
                if ((ctx.fba & 1u) != 0u)
                    pixel = _mm256_or_si256(pixel, _mm256_set1_epi32(static_cast<int>(0x80000000u)));
                const __m256i merged = _mm256_or_si256(_mm256_andnot_si256(colorBits, dest), _mm256_and_si256(pixel, colorBits));
                if (p.scaled)
                    _mm256_storeu_si256(reinterpret_cast<__m256i *>(frameColumn), merged);
                else
                    storeRow(frameColumn, rowOdd, merged);
            }
        }

        using SpanFn = void (*)(const Setup &, int, int, int);

        SpanFn spanFor(const GSDrawState &state, const Texture &texture)
        {
            if (!state.prim.tme)
                return drawSpan<false, false, false>;
            if (texture.indices)
                return state.linearFilter ? drawSpan<true, true, true> : drawSpan<true, true, false>;
            return state.linearFilter ? drawSpan<true, false, true> : drawSpan<true, false, false>;
        }
    }

    template <typename Row>
    GS_FAST_INLINE void forOwnedRows(int y0, int y1, int scale, const RowOwner &owner, Row &&row)
    {
        const uint32_t height = static_cast<uint32_t>(scale) << kRowGroupShift;
        const uint32_t first = static_cast<uint32_t>(y0) / height;
        uint32_t group = first + (owner.index + owner.count - first % owner.count) % owner.count;
        for (; static_cast<int>(group * height) <= y1; group += owner.count)
        {
            const int end = std::min(y1, static_cast<int>((group + 1u) * height) - 1);
            for (int y = std::max(y0, static_cast<int>(group * height)); y <= end; ++y)
                row(y);
        }
    }

    void CopyRows(const uint8_t *vram, uint32_t fbp, uint32_t fbw, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, uint32_t *out, const RowOwner &owner)
    {
        const __m256i opaque = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        forOwnedRows(static_cast<int>(y0), static_cast<int>(y0 + height) - 1, 1, owner, [&](int row)
        {
            const uint32_t y = static_cast<uint32_t>(row);
            uint32_t *target = out + static_cast<size_t>(y - y0) * width;
            for (uint32_t x = x0 & ~7u; x < x0 + width; x += 8u)
            {
                const uint8_t *column = vram + (GSMem::TargetOffset<GSMem::C32>(GSInternal::framePageBaseToBlock(fbp), fbw, x, y & ~1u) & ~63u);
                const __m256i pixels = _mm256_or_si256(loadRow(column, y & 1u), opaque);
                if (x >= x0 && x + 8u <= x0 + width)
                {
                    _mm256_storeu_si256(reinterpret_cast<__m256i *>(target + (x - x0)), pixels);
                    continue;
                }
                alignas(32) uint32_t some[8];
                _mm256_store_si256(reinterpret_cast<__m256i *>(some), pixels);
                for (uint32_t k = 0; k < 8u; ++k)
                    if (x + k >= x0 && x + k < x0 + width)
                        target[x + k - x0] = some[k];
            }
        });
    }

    void CopyRows(const ScaledTarget &source, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, uint32_t *out, const RowOwner &owner)
    {
        const __m256i opaque = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        forOwnedRows(static_cast<int>(y0), static_cast<int>(y0 + height) - 1, source.scale, owner, [&](int row)
        {
            const uint32_t *from = source.color + static_cast<size_t>(row) * source.stride + x0;
            uint32_t *target = out + static_cast<size_t>(static_cast<uint32_t>(row) - y0) * width;
            uint32_t x = 0;
            for (; x + 8u <= width; x += 8u)
                _mm256_storeu_si256(reinterpret_cast<__m256i *>(target + x), _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(from + x)), opaque));
            for (; x < width; ++x)
                target[x] = from[x] | 0xFF000000u;
        });
    }

    static uint64_t drawOn(uint8_t *vram, uint8_t *depthMemory, const ScaledTarget *target, const GSDrawState &state, const GSVertex *v, const Texture &texture, const uint32_t *clut, const RowOwner &owner)
    {
        const int scale = target ? target->scale : 1;
        const GSContext &ctx = state.context;
        const bool sprite = state.prim.type == GS_PRIM_SPRITE;
        const double ofx = static_cast<double>(ctx.xyoffset.ofx) / 16.0, ofy = static_cast<double>(ctx.xyoffset.ofy) / 16.0;
        const uint32_t count = sprite ? 2u : 3u;
        double px[3], py[3];
        double minX = 1.0e30, maxX = -1.0e30, minY = 1.0e30, maxY = -1.0e30;
        for (uint32_t i = 0; i < count; ++i)
        {
            px[i] = (static_cast<double>(v[i].x) - ofx) * scale;
            py[i] = (static_cast<double>(v[i].y) - ofy) * scale;
            minX = std::min(minX, px[i]), maxX = std::max(maxX, px[i]);
            minY = std::min(minY, py[i]), maxY = std::max(maxY, py[i]);
        }
        // A pixel is covered when its integer position lies in [left, right) x [top, bottom).
        int clipX0 = ctx.scissor.x0 * scale, clipX1 = (ctx.scissor.x1 + 1) * scale - 1, clipY1 = (ctx.scissor.y1 + 1) * scale - 1;
        if (target)
        {
            clipX1 = std::min(clipX1, static_cast<int>(target->stride) - 1);
            clipY1 = std::min(clipY1, static_cast<int>(target->height) - 1);
            if (sprite)
            {
                // Exactly the GS pixels it covers, so 2D pieces keep fitting together.
                auto snap = [scale](double c) { return std::ceil(c / scale) * scale; };
                minX = snap(minX), maxX = snap(maxX), minY = snap(minY), maxY = snap(maxY);
            }
        }
        const int y0 = std::max({static_cast<int>(std::ceil(minY)), static_cast<int>(ctx.scissor.y0) * scale});
        const int y1 = std::min({static_cast<int>(std::ceil(maxY)) - 1, clipY1});
        if (y0 > y1 || minX > clipX1 || maxX <= clipX0)
            return 0u;

        Setup p;
        p.state = &state;
        p.ctx = &ctx;
        p.vram = vram;
        p.depthMemory = depthMemory;
        p.scaled = target;
        p.texture = texture;
        p.clut = clut;
        p.originX = px[0];
        p.originY = py[0];
        p.fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        p.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        p.zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
        p.ztst = static_cast<uint32_t>((ctx.test >> 17u) & 3u);
        if (p.ztst == 0u)
            return 0u;
        p.zwrite = !ctx.zbuf.zmask;
        if (UsesDepth(state))
        {
            switch (ctx.zbuf.psm)
            {
            case GS_PSM_Z24:
            case GS_PSM_CT24:
                p.depth = DepthKind::Z24;
                break;
            case GS_PSM_Z32:
            case GS_PSM_CT32:
                p.depth = DepthKind::Z32;
                break;
            default:
                p.depth = DepthKind::Z16;
                break;
            }
            p.depthOffset = GSMem::TargetPixelOffset(ctx.zbuf.psm);
        }
        p.alphaTest = (ctx.test & 1u) != 0u && ((ctx.test >> 1u) & 7u) != 1u;
        p.date = ((ctx.test >> 14u) & 1u) != 0u && ctx.frame.psm == GS_PSM_CT32;
        p.datm = ((ctx.test >> 15u) & 1u) != 0u;
        p.frameMask = ~ctx.frame.fbmsk;
        if (ctx.frame.psm == GS_PSM_CT24)
            p.frameMask &= 0x00FFFFFFu;

        const double texW = static_cast<double>(state.textureWidth) * 256.0, texH = static_cast<double>(state.textureHeight) * 256.0;
        double sv[3] = {}, tv[3] = {}, qv[3] = {1.0, 1.0, 1.0};
        if (state.prim.tme)
        {
            if (state.prim.fst)
            {
                for (uint32_t i = 0; i < count; ++i)
                {
                    sv[i] = static_cast<double>(v[i].u) * 16.0;
                    tv[i] = static_cast<double>(v[i].v) * 16.0;
                }
            }
            else
            {
                for (uint32_t i = 0; i < count; ++i)
                {
                    sv[i] = static_cast<double>(v[i].s) * texW;
                    tv[i] = static_cast<double>(v[i].t) * texH;
                    qv[i] = static_cast<double>(sprite ? v[1].q : v[i].q);
                }
                p.affine = qv[0] == qv[1] && (sprite || qv[1] == qv[2]) && qv[0] != 0.0;
                if (p.affine)
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        sv[i] /= qv[0];
                        tv[i] /= qv[0];
                    }
            }
        }
        const SpanFn span = spanFor(state, texture);
        const GSVertex &last = v[count - 1u];
        p.rgba = static_cast<uint32_t>(last.r) | (static_cast<uint32_t>(last.g) << 8u) | (static_cast<uint32_t>(last.b) << 16u) | (static_cast<uint32_t>(last.a) << 24u);

        uint64_t pixels = 0u;
        if (sprite)
        {
            const double w = px[1] - px[0], h = py[1] - py[0];
            p.s = {sv[0], w != 0.0 ? (sv[1] - sv[0]) / w : 0.0, 0.0};
            p.t = {tv[0], 0.0, h != 0.0 ? (tv[1] - tv[0]) / h : 0.0};
            p.z = {v[1].z, 0.0, 0.0};
            p.fog = {static_cast<double>(v[1].fog), 0.0, 0.0};
            const int x0 = std::max(static_cast<int>(std::ceil(minX)), clipX0);
            const int x1 = std::min(static_cast<int>(std::ceil(maxX)) - 1, clipX1);
            if (x0 > x1)
                return 0u;
            forOwnedRows(y0, y1, scale, owner, [&](int y) { span(p, y, x0, x1); });
            return static_cast<uint64_t>(y1 - y0 + 1) * static_cast<uint64_t>(x1 - x0 + 1);
        }

        const double ax = px[1] - px[0], ay = py[1] - py[0], bx = px[2] - px[0], by = py[2] - py[0];
        const double area = ax * by - bx * ay;
        if (area == 0.0)
            return 0u;
        const double inverse = 1.0 / area;
        auto plane = [&](double a0, double a1, double a2) -> Plane
        {
            const double d1 = a1 - a0, d2 = a2 - a0;
            return {a0, (d1 * by - d2 * ay) * inverse, (d2 * ax - d1 * bx) * inverse};
        };
        if (state.prim.tme)
        {
            p.s = plane(sv[0], sv[1], sv[2]);
            p.t = plane(tv[0], tv[1], tv[2]);
            if (!p.affine)
                p.q = plane(qv[0], qv[1], qv[2]);
        }
        if (p.depth != DepthKind::None)
            p.z = plane(v[0].z, v[1].z, v[2].z);
        if (state.prim.fge)
        {
            p.fog = plane(v[0].fog, v[1].fog, v[2].fog);
            p.fog.base += 1.0 / 64.0;
        }
        if (state.prim.iip)
        {
            auto pack = [](const GSVertex &x)
            { return static_cast<uint32_t>(x.r) | (static_cast<uint32_t>(x.g) << 8u) | (static_cast<uint32_t>(x.b) << 16u) | (static_cast<uint32_t>(x.a) << 24u); };
            p.flatColor = pack(v[0]) == pack(v[1]) && pack(v[1]) == pack(v[2]);
            if (!p.flatColor)
            {
                p.color[0] = plane(v[0].r, v[1].r, v[2].r);
                p.color[1] = plane(v[0].g, v[1].g, v[2].g);
                p.color[2] = plane(v[0].b, v[1].b, v[2].b);
                p.color[3] = plane(v[0].a, v[1].a, v[2].a);
            }
        }

        // Edges run from their upper to their lower vertex, so two triangles sharing one compute the same limit.
        int order[3] = {0, 1, 2};
        std::sort(order, order + 3, [&](int a, int b) { return py[a] < py[b] || (py[a] == py[b] && px[a] < px[b]); });
        struct Edge
        {
            double x, y, slope;
            double at(double row) const { return x + (row - y) * slope; }
        };
        auto edge = [&](int a, int b) -> Edge
        {
            const double h = py[b] - py[a];
            return {px[a], py[a], h > 0.0 ? (px[b] - px[a]) / h : 0.0};
        };
        const Edge whole = edge(order[0], order[2]), upper = edge(order[0], order[1]), lower = edge(order[1], order[2]);
        const double middle = py[order[1]];
        forOwnedRows(y0, y1, scale, owner, [&](int y)
        {
            const double row = static_cast<double>(y);
            double left = whole.at(row), right = row < middle ? upper.at(row) : lower.at(row);
            if (left > right)
                std::swap(left, right);
            const int x0 = std::max(static_cast<int>(std::ceil(std::max(left, minX))), clipX0);
            const int x1 = std::min(static_cast<int>(std::ceil(std::min(right, maxX))) - 1, clipX1);
            if (x0 > x1)
                return;
            span(p, y, x0, x1);
            pixels += static_cast<uint64_t>(x1 - x0 + 1);
        });
        return pixels;
    }

    uint64_t Draw(uint8_t *vram, uint8_t *depthMemory, const GSDrawState &state, const GSVertex *vertices, const Texture &texture, const uint32_t *clut, const RowOwner &owner)
    {
        return drawOn(vram, depthMemory, nullptr, state, vertices, texture, clut, owner);
    }
    uint64_t DrawScaled(const ScaledTarget &target, const GSDrawState &state, const GSVertex *vertices, const Texture &texture, const uint32_t *clut, const RowOwner &owner)
    {
        return drawOn(nullptr, nullptr, &target, state, vertices, texture, clut, owner);
    }
#else
    void CopyRows(const uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *, const RowOwner &) {}
    void CopyRows(const ScaledTarget &, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *, const RowOwner &) {}
    uint64_t DrawScaled(const ScaledTarget &, const GSDrawState &, const GSVertex *, const Texture &, const uint32_t *, const RowOwner &)
    {
        return 0u;
    }
    uint64_t Draw(uint8_t *, uint8_t *, const GSDrawState &, const GSVertex *, const Texture &, const uint32_t *, const RowOwner &)
    {
        return 0u;
    }
#endif
}
