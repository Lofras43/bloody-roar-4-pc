#include "texture_enlarger.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <immintrin.h>

namespace
{
    float half(uint16_t h)
    {
        const uint32_t sign = (h & 0x8000u) << 16u, exponent = (h >> 10u) & 31u, fraction = h & 0x3FFu;
        if (exponent == 0u)
        {
            const float v = std::ldexp(static_cast<float>(fraction), -24);
            return sign ? -v : v;
        }
        const uint32_t bits = sign | ((exponent + 112u) << 23u) | (fraction << 13u);
        float out;
        std::memcpy(&out, &bits, 4);
        return out;
    }

    // Pixels hold their channels together, in eights; one pixel of zeros around.
    struct Volume
    {
        int width = 0, height = 0, blocks = 0;
        std::vector<float> data;
        void resize(int w, int h, int channels)
        {
            width = w, height = h, blocks = (channels + 7) / 8;
            data.assign(static_cast<size_t>(w + 2) * (h + 2) * blocks * 8u, 0.0f);
        }
        float *at(int x, int y) { return data.data() + (static_cast<size_t>(y + 1) * (width + 2) + x + 1) * blocks * 8u; }
        const float *at(int x, int y) const { return data.data() + (static_cast<size_t>(y + 1) * (width + 2) + x + 1) * blocks * 8u; }
    };

    // `kPixels` neighbours of one row, sixteen channels of the result.
    template <int kPixels>
    void kernel(const Volume &from, int x, int y, int in, const float *w0, const float *w1, const float *bias, const float *slope, float *to, size_t pixel)
    {
        __m256 a[kPixels], b[kPixels];
        for (int p = 0; p < kPixels; ++p)
            a[p] = _mm256_loadu_ps(bias), b[p] = _mm256_loadu_ps(bias + 8);
        const size_t step = static_cast<size_t>(from.blocks) * 8u;
        for (int ky = 0; ky < 3; ++ky)
            for (int kx = 0; kx < 3; ++kx)
            {
                const float *source = from.at(x + kx - 1, y + ky - 1);
                for (int c = 0; c < in; ++c, w0 += 8, w1 += 8)
                {
                    const __m256 u = _mm256_loadu_ps(w0), v = _mm256_loadu_ps(w1);
                    for (int p = 0; p < kPixels; ++p)
                    {
                        const __m256 value = _mm256_broadcast_ss(source + static_cast<size_t>(p) * step + c);
                        a[p] = _mm256_fmadd_ps(value, u, a[p]);
                        b[p] = _mm256_fmadd_ps(value, v, b[p]);
                    }
                }
            }
        const __m256 zero = _mm256_setzero_ps();
        for (int p = 0; p < kPixels; ++p)
        {
            if (slope)
            {
                a[p] = _mm256_blendv_ps(a[p], _mm256_mul_ps(a[p], _mm256_loadu_ps(slope)), _mm256_cmp_ps(a[p], zero, _CMP_LT_OQ));
                b[p] = _mm256_blendv_ps(b[p], _mm256_mul_ps(b[p], _mm256_loadu_ps(slope + 8)), _mm256_cmp_ps(b[p], zero, _CMP_LT_OQ));
            }
            _mm256_storeu_ps(to + static_cast<size_t>(p) * pixel, a[p]);
            _mm256_storeu_ps(to + static_cast<size_t>(p) * pixel + 8, b[p]);
        }
    }
}

TextureEnlarger::TextureEnlarger(const unsigned char *model, size_t size)
{
    const unsigned char *at = model, *end = model + size;
    auto number = [&]
    {
        uint32_t v = 0;
        if (end - at >= 4)
            std::memcpy(&v, at, 4);
        at += 4;
        return v;
    };
    if (size < 8u || std::memcmp(model, "L53N", 4) != 0)
        return;
    at += 4;
    std::vector<Layer> layers(number());
    for (Layer &layer : layers)
    {
        layer.in = static_cast<int>(number());
        layer.out = static_cast<int>(number());
        layer.rectified = number() != 0u;
        const size_t weights = static_cast<size_t>(layer.in) * layer.out * 9u, all = (weights + layer.out * (layer.rectified ? 2u : 1u)) * 2u;
        if (layer.out % 16 != 0 || static_cast<size_t>(end - at) < all)
            return;
        auto value = [&](size_t i) { uint16_t h; std::memcpy(&h, at + i * 2u, 2); return half(h); };
        layer.weights.resize(weights);
        for (int o = 0; o < layer.out; ++o)
            for (int i = 0; i < layer.in; ++i)
                for (int k = 0; k < 9; ++k)
                    layer.weights[((static_cast<size_t>(o / 8) * 9u + k) * layer.in + i) * 8u + o % 8] = value((static_cast<size_t>(o) * layer.in + i) * 9u + k);
        for (int o = 0; o < layer.out; ++o)
        {
            layer.bias.push_back(value(weights + o));
            if (layer.rectified)
                layer.slope.push_back(value(weights + layer.out + o));
        }
        at += all;
    }
    m_layers = std::move(layers);
}

bool TextureEnlarger::run(const std::vector<float> &planes, int width, int height, std::vector<float> &out, bool (*stop)()) const
{
    Volume from, to;
    from.resize(width, height, 3);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (int c = 0; c < 3; ++c)
                from.at(x, y)[c] = planes[(static_cast<size_t>(c) * height + y) * width + x];
    for (const Layer &layer : m_layers)
    {
        if (stop && stop())
            return false;
        to.resize(width, height, layer.out);
        const size_t pixel = static_cast<size_t>(to.blocks) * 8u, block = static_cast<size_t>(layer.in) * 9u * 8u;
        for (int y = 0; y < height; ++y)
            for (int o = 0; o < layer.out; o += 16)
            {
                const float *w0 = layer.weights.data() + static_cast<size_t>(o / 8) * block, *w1 = w0 + block;
                const float *bias = layer.bias.data() + o, *slope = layer.rectified ? layer.slope.data() + o : nullptr;
                int x = 0;
                for (; x + 6 <= width; x += 6)
                    kernel<6>(from, x, y, layer.in, w0, w1, bias, slope, to.at(x, y) + o, pixel);
                for (; x < width; ++x)
                    kernel<1>(from, x, y, layer.in, w0, w1, bias, slope, to.at(x, y) + o, pixel);
            }
        std::swap(from, to);
    }
    // Sixteen pixels of three planes for each, on top of the pixel as it was.
    const int w = width * kTimes;
    out.resize(static_cast<size_t>(w) * height * kTimes * 3u);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            const float *p = from.at(x, y);
            for (int c = 0; c < 3; ++c)
                for (int s = 0; s < kTimes * kTimes; ++s)
                    out[(static_cast<size_t>(y * kTimes + s / kTimes) * w + x * kTimes + s % kTimes) * 3u + c] = p[c * kTimes * kTimes + s] + planes[(static_cast<size_t>(c) * height + y) * width + x];
        }
    return true;
}

std::vector<uint32_t> TextureEnlarger::enlarge(const uint32_t *rgba, int width, int height, bool wrapU, bool wrapV, bool (*stop)()) const
{
    if (!ready() || width <= 0 || height <= 0)
        return {};
    // Room around, so the borders see something: the other side of a picture that repeats, otherwise themselves.
    constexpr int kEdge = 8;
    const int w = width + 2 * kEdge, h = height + 2 * kEdge;
    auto place = [](int v, int size, bool wrap) { return wrap ? ((v % size) + size) % size : std::clamp(v, 0, size - 1); };

    // What cannot be seen has any colour at all, and it would bleed into the edges: give it that of its neighbours.
    std::vector<uint32_t> filled(rgba, rgba + static_cast<size_t>(width) * height);
    bool clear = false, opaque = true;
    uint32_t top = 0;
    for (uint32_t c : filled)
    {
        clear = clear || (c >> 24u) == 0u;
        top = std::max(top, c >> 24u);
    }
    for (uint32_t c : filled)
        opaque = opaque && (c >> 24u) == top;
    if (clear && top != 0u)
    {
        std::vector<uint8_t> known(filled.size());
        for (size_t i = 0; i < filled.size(); ++i)
            known[i] = (filled[i] >> 24u) != 0u;
        for (int pass = 0; pass < 6; ++pass)
        {
            std::vector<uint8_t> next = known;
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x)
                {
                    const size_t i = static_cast<size_t>(y) * width + x;
                    if (known[i])
                        continue;
                    uint32_t r = 0, g = 0, b = 0, n = 0;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const size_t j = static_cast<size_t>(place(y + dy, height, wrapV)) * width + place(x + dx, width, wrapU);
                            if (known[j])
                                r += filled[j] & 255u, g += (filled[j] >> 8u) & 255u, b += (filled[j] >> 16u) & 255u, ++n;
                        }
                    if (n)
                    {
                        filled[i] = (filled[i] & 0xFF000000u) | (r / n) | ((g / n) << 8u) | ((b / n) << 16u);
                        next[i] = 1u;
                    }
                }
            known.swap(next);
        }
    }

    std::vector<float> planes(static_cast<size_t>(w) * h * 3u), shape(opaque ? 0u : static_cast<size_t>(w) * h * 3u), color, alpha;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            const uint32_t c = filled[static_cast<size_t>(place(y - kEdge, height, wrapV)) * width + place(x - kEdge, width, wrapU)];
            const size_t i = static_cast<size_t>(y) * w + x, plane = static_cast<size_t>(w) * h;
            for (size_t k = 0; k < 3u; ++k)
            {
                planes[plane * k + i] = static_cast<float>((c >> (8u * k)) & 255u) / 255.0f;
                if (!opaque)
                    shape[plane * k + i] = static_cast<float>(c >> 24u) / static_cast<float>(top);
            }
        }
    if (!run(planes, w, h, color, stop) || (!opaque && !run(shape, w, h, alpha, stop)))
        return {};
    std::vector<uint32_t> out(static_cast<size_t>(width) * height * kTimes * kTimes);
    auto byte = [](float v, float most) { return static_cast<uint32_t>(std::clamp(v * most + 0.5f, 0.0f, most)); };
    for (int y = 0; y < height * kTimes; ++y)
        for (int x = 0; x < width * kTimes; ++x)
        {
            const size_t i = (static_cast<size_t>(y + kEdge * kTimes) * w * kTimes + x + kEdge * kTimes) * 3u;
            const uint32_t a = opaque ? top : byte((alpha[i] + alpha[i + 1u] + alpha[i + 2u]) / 3.0f, static_cast<float>(top));
            out[static_cast<size_t>(y) * width * kTimes + x] = byte(color[i], 255.0f) | (byte(color[i + 1u], 255.0f) << 8u) | (byte(color[i + 2u], 255.0f) << 16u) | (a << 24u);
        }
    return out;
}
