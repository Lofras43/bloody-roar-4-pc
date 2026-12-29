#include "launcher_internal.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>

// raylib leaves JPG out of its own copy.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 16384
#include "stb_image.h"

namespace launcher
{
    namespace
    {
        // How a phone says the picture has to be turned: 1 to 8, as in EXIF.
        int orientation(const unsigned char *d, size_t size)
        {
            if (size < 4u || d[0] != 0xFFu || d[1] != 0xD8u)
                return 1;
            for (size_t at = 2; at + 4u <= size && d[at] == 0xFFu && d[at + 1u] != 0xDAu;)
            {
                const size_t length = static_cast<size_t>(d[at + 2u]) << 8u | d[at + 3u];
                if (d[at + 1u] == 0xE1u && length >= 16u && at + 2u + length <= size && std::equal(d + at + 4u, d + at + 8u, "Exif"))
                {
                    const unsigned char *t = d + at + 10u;
                    const size_t room = length - 8u;
                    const bool little = t[0] == 'I';
                    auto two = [&](size_t i) -> size_t { return i + 2u > room ? 0u : little ? t[i] | t[i + 1u] << 8u : t[i] << 8u | t[i + 1u]; };
                    auto four = [&](size_t i) { return little ? two(i) | two(i + 2u) << 16u : two(i) << 16u | two(i + 2u); };
                    const size_t entries = four(4);
                    if (entries >= room)
                        return 1;
                    for (size_t i = 0, count = two(entries); i < count; ++i)
                        if (two(entries + 2u + i * 12u) == 0x0112u)
                        {
                            const size_t value = two(entries + 2u + i * 12u + 8u);
                            return value >= 1u && value <= 8u ? static_cast<int>(value) : 1;
                        }
                    return 1;
                }
                at += 2u + length;
            }
            return 1;
        }
    }

    // Each pixel is the average of those it covers, or the nearest when there are fewer.
    std::vector<uint8_t> shrinkPortrait(const std::vector<uint8_t> &rgb, int from, int to)
    {
        std::vector<uint8_t> out(static_cast<size_t>(to) * to * 3u);
        if (rgb.size() != static_cast<size_t>(from) * from * 3u)
            return {};
        for (int y = 0; y < to; ++y)
            for (int x = 0; x < to; ++x)
            {
                const int x0 = static_cast<int>(static_cast<int64_t>(x) * from / to), x1 = std::max(x0 + 1, static_cast<int>(static_cast<int64_t>(x + 1) * from / to));
                const int y0 = static_cast<int>(static_cast<int64_t>(y) * from / to), y1 = std::max(y0 + 1, static_cast<int>(static_cast<int64_t>(y + 1) * from / to));
                for (int c = 0; c < 3; ++c)
                {
                    uint64_t sum = 0;
                    for (int sy = y0; sy < y1; ++sy)
                        for (int sx = x0; sx < x1; ++sx)
                            sum += rgb[(static_cast<size_t>(sy) * from + sx) * 3u + c];
                    out[(static_cast<size_t>(y) * to + x) * 3u + c] = static_cast<uint8_t>(sum / (static_cast<uint64_t>(x1 - x0) * (y1 - y0)));
                }
            }
        return out;
    }

    std::vector<uint8_t> decodeFrame(const unsigned char *data, size_t size, int &width, int &height)
    {
        int channels = 0;
        stbi_uc *pixels = stbi_load_from_memory(data, static_cast<int>(size), &width, &height, &channels, 3);
        if (!pixels)
            return {};
        std::vector<uint8_t> out(pixels, pixels + static_cast<size_t>(width) * height * 3u);
        stbi_image_free(pixels);
        return out;
    }

    std::vector<uint8_t> decodePortrait(const unsigned char *data, size_t size)
    {
        int w = 0, h = 0, channels = 0;
        stbi_uc *pixels = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &channels, 4);
        if (!pixels)
            return {};
        const int side = std::min(w, h), turn = orientation(data, size);
        // A tall picture is of somebody: the face is nearer the top.
        const bool sideways = turn >= 5;
        const int shownW = sideways ? h : w, shownH = sideways ? w : h;
        const int left = (shownW - side) / 2, top = (shownH - side) / 4;
        std::vector<uint8_t> square(static_cast<size_t>(side) * side * 3u);
        static const int kBack[3] = {28, 18, 22};
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x)
            {
                const int u = x + left, v = y + top;
                int sx = u, sy = v;
                switch (turn)
                {
                case 2: sx = w - 1 - u; break;
                case 3: sx = w - 1 - u, sy = h - 1 - v; break;
                case 4: sy = h - 1 - v; break;
                case 5: sx = v, sy = u; break;
                case 6: sx = v, sy = h - 1 - u; break;
                case 7: sx = w - 1 - v, sy = h - 1 - u; break;
                case 8: sx = w - 1 - v, sy = u; break;
                default: break;
                }
                const stbi_uc *p = pixels + (static_cast<size_t>(sy) * w + sx) * 4u;
                for (int c = 0; c < 3; ++c)
                    square[(static_cast<size_t>(y) * side + x) * 3u + c] = static_cast<uint8_t>((p[c] * p[3] + kBack[c] * (255 - p[3])) / 255);
            }
        stbi_image_free(pixels);
        return shrinkPortrait(square, side, kPortraitSize);
    }

    std::vector<uint8_t> loadPortrait(const std::filesystem::path &file)
    {
        std::error_code e;
        const auto size = std::filesystem::file_size(file, e);
        if (e || size == 0u || size > (64u << 20u))
            return {};
        std::ifstream in(file, std::ios::binary);
        const std::vector<char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return decodePortrait(reinterpret_cast<const unsigned char *>(data.data()), data.size());
    }
}
