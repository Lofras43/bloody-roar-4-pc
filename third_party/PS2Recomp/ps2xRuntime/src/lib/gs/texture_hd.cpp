#include "texture_hd.h"
#include "texture_enlarger.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>

// What raylib packs data with; asked directly, as raylib notes every use in the log.
#include "sdefl.h"
#include "sinfl.h"

#if defined(_WIN32)
// Without windows.h, whose names are raylib's too.
extern "C" __declspec(dllimport) void *__stdcall GetCurrentThread();
extern "C" __declspec(dllimport) int __stdcall SetThreadPriority(void *, int);
#define BR4_SECTION ".section .rdata,\"dr\"\n"
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#define BR4_SECTION ".section .rodata,\"a\"\n"
#endif

__asm__(BR4_SECTION ".balign 16\n.globl br4_model\nbr4_model:\n.incbin \"" BR4_MODEL "\"\n.globl br4_model_end\nbr4_model_end:\n.byte 0\n.balign 16\n.text\n");
extern "C" const unsigned char br4_model[], br4_model_end[];

namespace fs = std::filesystem;

namespace
{
    constexpr uint32_t kMagic = 0x3148444Cu; // "LDH1"

    std::vector<uint32_t> halved(const std::vector<uint32_t> &from, int width, int height)
    {
        std::vector<uint32_t> out(static_cast<size_t>(width / 2) * (height / 2));
        for (int y = 0; y < height / 2; ++y)
            for (int x = 0; x < width / 2; ++x)
            {
                const uint32_t *p = from.data() + static_cast<size_t>(y) * 2u * width + static_cast<size_t>(x) * 2u;
                const uint32_t four[4] = {p[0], p[1], p[width], p[width + 1]};
                uint32_t result = 0;
                for (uint32_t shift = 0; shift < 32u; shift += 8u)
                {
                    uint32_t sum = 2;
                    for (uint32_t c : four)
                        sum += (c >> shift) & 255u;
                    result |= (sum / 4u) << shift;
                }
                out[static_cast<size_t>(y) * (width / 2) + x] = result;
            }
        return out;
    }
}

std::atomic<bool> TextureHd::s_on{true};
std::atomic<bool> TextureHd::s_stop{false};

const TextureEnlarger &TextureEnlarger::instance()
{
    static const TextureEnlarger one(br4_model, static_cast<size_t>(br4_model_end - br4_model));
    return one;
}

TextureHd::TextureHd(std::string folder) : m_folder(std::move(folder))
{
    std::error_code e;
    fs::create_directories(m_folder, e);
    s_stop = false;
    // The game needs four or five threads for itself.
    const int cores = static_cast<int>(std::thread::hardware_concurrency());
    const char *wanted = std::getenv("PS2X_HD_THREADS");
    const int count = wanted ? std::clamp(std::atoi(wanted), 1, 32) : std::clamp((cores - 6) / 3, 1, 5);
    for (int i = 0; i < count; ++i)
        m_threads.emplace_back([this] { work(); });
}

TextureHd::~TextureHd()
{
    s_stop = true;
    m_ready.notify_all();
    for (std::thread &t : m_threads)
        t.join();
}

void TextureHd::want(uint64_t key, std::vector<uint32_t> pixels, int width, int height, bool wrapU, bool wrapV)
{
    // PS2X_HD_DUMP=<folder> keeps the originals, for tests.
    if (const char *dump = std::getenv("PS2X_HD_DUMP"))
    {
        char name[80];
        std::snprintf(name, sizeof(name), "/%016llx_%d_%d_%d_%d.rgba", static_cast<unsigned long long>(key), width, height, wrapU, wrapV);
        std::ofstream(std::string(dump) + name, std::ios::binary).write(reinterpret_cast<const char *>(pixels.data()), static_cast<std::streamsize>(pixels.size() * 4u));
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.push_back({key, std::move(pixels), width, height, wrapU, wrapV});
    }
    m_ready.notify_one();
}

bool TextureHd::take(Result &out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_done.empty())
        return false;
    out = std::move(m_done.front());
    m_done.pop_front();
    return true;
}

size_t TextureHd::waiting()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_jobs.size() + m_slow.size() + m_busy;
}

bool TextureHd::load(uint64_t key, int width, int height, std::vector<uint32_t> &out) const
{
    char name[40];
    std::snprintf(name, sizeof(name), "/%016llx.hd", static_cast<unsigned long long>(key));
    std::ifstream in(m_folder + name, std::ios::binary);
    if (!in)
        return false;
    const std::vector<char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    uint32_t head[3];
    if (data.size() < sizeof(head))
        return false;
    std::memcpy(head, data.data(), sizeof(head));
    if (head[0] != kMagic || head[1] != static_cast<uint32_t>(width) || head[2] != static_cast<uint32_t>(height))
        return false;
    std::vector<unsigned char> raw(static_cast<size_t>(width) * height * 4u + 64u);
    const int size = sinflate(raw.data(), static_cast<int>(raw.size()), data.data() + sizeof(head), static_cast<int>(data.size() - sizeof(head)));
    const bool whole = size == width * height * 4;
    if (whole)
    {
        // Kept as differences to the pixel on the left, plane by plane.
        out.assign(static_cast<size_t>(width) * height, 0u);
        const size_t count = out.size();
        for (size_t c = 0; c < 4u; ++c)
            for (int y = 0; y < height; ++y)
            {
                uint8_t last = 0;
                for (int x = 0; x < width; ++x)
                {
                    const size_t i = static_cast<size_t>(y) * width + x;
                    last = static_cast<uint8_t>(last + raw[count * c + i]);
                    out[i] |= static_cast<uint32_t>(last) << (8u * c);
                }
            }
    }
    return whole;
}

void TextureHd::store(uint64_t key, int width, int height, const std::vector<uint32_t> &pixels) const
{
    const size_t count = pixels.size();
    std::vector<unsigned char> raw(count * 4u);
    for (size_t c = 0; c < 4u; ++c)
        for (int y = 0; y < height; ++y)
        {
            uint8_t last = 0;
            for (int x = 0; x < width; ++x)
            {
                const size_t i = static_cast<size_t>(y) * width + x;
                const uint8_t now = static_cast<uint8_t>(pixels[i] >> (8u * c));
                raw[count * c + i] = static_cast<unsigned char>(now - last);
                last = now;
            }
        }
    const auto state = std::make_unique<sdefl>();
    std::vector<unsigned char> packed(static_cast<size_t>(sdefl_bound(static_cast<int>(raw.size()))));
    int size = sdeflate(state.get(), packed.data(), raw.data(), static_cast<int>(raw.size()), 5);
    char name[40];
    std::snprintf(name, sizeof(name), "/%016llx.hd", static_cast<unsigned long long>(key));
    const uint32_t head[3] = {kMagic, static_cast<uint32_t>(width), static_cast<uint32_t>(height)};
    const std::string path = m_folder + name;
    {
        std::ofstream out(path + ".tmp", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(head), sizeof(head));
        out.write(reinterpret_cast<const char *>(packed.data()), size);
        out.flush();
        if (!out)
            size = 0;
    }
    std::error_code e;
    // Half a file would be taken for a whole one.
    size != 0 ? fs::rename(path + ".tmp", path, e) : static_cast<void>(fs::remove(path + ".tmp", e));
}

void TextureHd::work()
{
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), -2);
#else
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 15);
#endif
    while (!s_stop)
    {
        Job job;
        bool make = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_ready.wait(lock, [this] { return s_stop || !m_jobs.empty() || !m_slow.empty(); });
            if (s_stop)
                return;
            // First what is only to be read, then the smallest: most there is to see for the time.
            make = m_jobs.empty();
            std::deque<Job> &from = make ? m_slow : m_jobs;
            auto at = from.begin();
            if (make)
                at = std::min_element(from.begin(), from.end(), [](const Job &a, const Job &b) { return a.width * a.height < b.width * b.height; });
            job = std::move(*at);
            from.erase(at);
            ++m_busy;
        }
        const int width = job.width * kTimes, height = job.height * kTimes;
        std::vector<uint32_t> large;
        bool done = !make && load(job.key, width, height, large);
        if (!done && make)
        {
            large = TextureEnlarger::instance().enlarge(job.pixels.data(), job.width, job.height, job.wrapU, job.wrapV, [] { return s_stop.load(); });
            done = !large.empty();
            if (done)
                store(job.key, width, height, large);
        }
        Result result;
        if (done)
        {
            result.key = job.key;
            result.width = width;
            result.height = height;
            result.levels[1] = halved(large, width, height);
            result.levels[2] = halved(result.levels[1], width / 2, height / 2);
            result.levels[0] = std::move(large);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        --m_busy;
        if (done)
            m_done.push_back(std::move(result));
        else if (!make)
        {
            m_slow.push_back(std::move(job));
            m_ready.notify_one();
        }
    }
}
