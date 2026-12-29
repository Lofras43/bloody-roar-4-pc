#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Makes a picture four times as large each way and draws in what is missing: a small network (Real-ESRGAN's
// realesr-general-x4v3, BSD-3) run with plain AVX2. Takes seconds for a large texture; safe from several threads.
class TextureEnlarger
{
public:
    static constexpr int kTimes = 4;
    static const TextureEnlarger &instance();
    explicit TextureEnlarger(const unsigned char *model, size_t size);
    bool ready() const { return !m_layers.empty(); }
    // RGBA8. `wrap`: the picture repeats, so its edges must meet. Stops early, with nothing, once `stop` says so.
    std::vector<uint32_t> enlarge(const uint32_t *rgba, int width, int height, bool wrapU, bool wrapV, bool (*stop)() = nullptr) const;

private:
    struct Layer
    {
        int in = 0, out = 0;
        bool rectified = false;
        std::vector<float> weights; // [out / 8][3][3][in][8]
        std::vector<float> bias, slope;
    };
    // Three planes in, 48 out; false when stopped.
    bool run(const std::vector<float> &planes, int width, int height, std::vector<float> &out, bool (*stop)()) const;
    std::vector<Layer> m_layers;
};
