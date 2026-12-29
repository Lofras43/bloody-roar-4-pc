#include "ps2_audio_stream.h"

#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

Spu2FrameRing::Spu2FrameRing(size_t capacityFrames, size_t prebufferFrames, size_t maxLatencyFrames, size_t targetLatencyFrames)
    : m_samples((capacityFrames + 1u) * 2u),
      m_capacity(capacityFrames + 1u),
      m_prebuffer(std::min(prebufferFrames, capacityFrames)),
      m_maxLatency(std::min(maxLatencyFrames, capacityFrames)),
      m_targetLatency(std::min(targetLatencyFrames, capacityFrames))
{
}

size_t Spu2FrameRing::available() const noexcept
{
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    return (write + m_capacity - read) % m_capacity;
}

size_t Spu2FrameRing::push(const int16_t *samples, size_t frames)
{
    const size_t write = m_writeIndex.load(std::memory_order_relaxed);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    const size_t free = m_capacity - 1u - (write + m_capacity - read) % m_capacity;
    const size_t count = std::min(frames, free);
    for (size_t i = 0; i < count;)
    {
        const size_t index = (write + i) % m_capacity;
        const size_t run = std::min(count - i, m_capacity - index);
        std::memcpy(&m_samples[index * 2u], samples + i * 2u, run * 2u * sizeof(int16_t));
        i += run;
    }
    m_writeIndex.store((write + count) % m_capacity, std::memory_order_release);
    return count;
}

// Overlapping pieces of the queue, 15 ms apart in the output. How far apart they are taken from the queue sets the
// tempo, and each is moved a little to where it continues the previous one best, so speed changes but pitch does
// not. At normal speed every piece starts exactly where the last one ended and the output is the input.
bool Spu2FrameRing::nextPiece()
{
    size_t read = m_readIndex.load(std::memory_order_relaxed);
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    size_t queued = (write + m_capacity - read) % m_capacity;

    if (m_starving && queued < m_prebuffer)
        return false;
    if (queued > m_maxLatency)
    {
        m_latencyDroppedFrames.fetch_add(queued - m_maxLatency, std::memory_order_relaxed);
        read = (read + queued - m_maxLatency) % m_capacity;
        queued = m_maxLatency;
        m_tail = false;
    }
    if (queued < kPiece + kOverlap)
    {
        m_readIndex.store(read, std::memory_order_release);
        return false;
    }
    m_starving = false;

    double wanted = 1.0;
    if (m_targetLatency != 0u)
    {
        const double fill = static_cast<double>(queued) / static_cast<double>(m_targetLatency);
        // Once out of balance, keep going until it is well filled again: the ordinary ups and downs of the queue
        // must not touch the sound.
        if (fill < 0.45)
            m_pull = -1;
        else if (fill > 1.5)
            m_pull = 1;
        else if ((m_pull < 0 && fill > 0.9) || (m_pull > 0 && fill < 1.1))
            m_pull = 0;
        if (m_pull < 0)
            wanted = std::clamp(0.25 + fill, 0.5, 0.96);
        else if (m_pull > 0)
            wanted = std::clamp(fill - 0.35, 1.04, 1.25);
    }
    m_tempo += (wanted - m_tempo) * 0.2;
    const bool steady = std::fabs(m_tempo - 1.0) < 0.01;

    auto at = [&](size_t frame, size_t channel) { return static_cast<float>(m_samples[((read + frame) % m_capacity) * 2u + channel]); };
    size_t best = 0u;
    if ((!steady || !m_joined) && m_tail)
    {
        // Where the coming samples look most like what would have followed the previous piece.
        const size_t reach = std::min<size_t>(kSeek, queued - kPiece - kOverlap);
        double bestScore = -1.0e30;
        for (size_t offset = 0; offset <= reach; offset += 4u)
        {
            double match = 0.0, energy = 1.0;
            for (size_t k = 0; k < kOverlap; k += 4u)
            {
                const float now = at(offset + k, 0) + at(offset + k, 1), before = m_fade[k * 2u] + m_fade[k * 2u + 1u];
                match += now * before;
                energy += now * now;
            }
            const double score = match / std::sqrt(energy);
            if (score > bestScore)
            {
                bestScore = score;
                best = offset;
            }
        }
    }
    for (size_t k = 0; k < kPiece; ++k)
    {
        const float in = m_tail && k < kOverlap ? (static_cast<float>(k) + 0.5f) / static_cast<float>(kOverlap) : 1.0f;
        for (size_t c = 0; c < 2u; ++c)
        {
            float v = at(best + k, c);
            if (in < 1.0f)
                v = v * in + m_fade[k * 2u + c] * (1.0f - in);
            m_piece[k * 2u + c] = static_cast<int16_t>(std::lrint(v));
        }
    }
    for (size_t k = 0; k < kOverlap; ++k)
        for (size_t c = 0; c < 2u; ++c)
            m_fade[k * 2u + c] = at(best + kPiece + k, c);
    m_tail = true;
    // Taking less than a piece plays it slower.
    size_t taken = steady ? best + kPiece : static_cast<size_t>(static_cast<double>(kPiece) * m_tempo);
    m_joined = steady;
    taken = std::min(taken, queued);
    if (steady)
        m_tempo = 1.0;
    m_readIndex.store((read + taken) % m_capacity, std::memory_order_release);
    m_pieceAt = 0u;
    return true;
}

size_t Spu2FrameRing::pop(int16_t *out, size_t frames)
{
    size_t produced = 0u;
    while (produced < frames)
    {
        if (m_pieceAt >= kPiece && !nextPiece())
            break;
        const size_t run = std::min(frames - produced, kPiece - m_pieceAt);
        std::memcpy(out + produced * 2u, m_piece.data() + m_pieceAt * 2u, run * 2u * sizeof(int16_t));
        m_pieceAt += run;
        produced += run;
    }
    if (produced < frames)
    {
        size_t k = 0u;
        if (m_tail)
        {
            // Fade out instead of stopping dead.
            for (; k < kOverlap && produced + k < frames; ++k)
                for (size_t c = 0; c < 2u; ++c)
                    out[(produced + k) * 2u + c] = static_cast<int16_t>(m_fade[k * 2u + c] * (1.0f - static_cast<float>(k) / static_cast<float>(kOverlap)));
            m_tail = false;
        }
        std::memset(out + (produced + k) * 2u, 0, (frames - produced - k) * 2u * sizeof(int16_t));
        if (!m_starving)
            m_underruns.fetch_add(1u, std::memory_order_relaxed);
        m_starving = true;
    }
    return produced;
}

namespace
{
    constexpr unsigned int kSpu2SampleRate = 48000u;
    // 250 ms of headroom, 40 ms to (re)start, playback rate held around 100 ms of queue, and never more
    // than 200 ms behind the game. A 5% rate swing covers the few percent the IOP's emulated 48 kHz
    // drifts from the device (fast at the title, slow when the EE misses vblanks) without cutting audio.
    constexpr size_t kRingFrames = kSpu2SampleRate / 4u;
    constexpr size_t kPrebufferFrames = kSpu2SampleRate / 25u;
    constexpr size_t kTargetLatencyFrames = kSpu2SampleRate / 10u;
    constexpr size_t kMaxLatencyFrames = kSpu2SampleRate / 5u;

    // raylib audio callbacks carry no user pointer.
    std::atomic<Spu2FrameRing *> g_activeRing{nullptr};

#if !defined(PLATFORM_VITA)
    void fillHostAudio(void *buffer, unsigned int frames)
    {
        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
        if (!ring)
        {
            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
            return;
        }
        ring->pop(static_cast<int16_t *>(buffer), frames);
    }
#endif
}

namespace
{
    std::atomic<uint64_t> g_pushedFrames{0};
}

uint64_t spu2AudioPushedFrames()
{
    return g_pushedFrames.load(std::memory_order_relaxed);
}

uint64_t spu2AudioUnderruns()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->underruns() : 0u;
}

uint64_t spu2AudioLatencyDroppedFrames()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->latencyDroppedFrames() : 0u;
}

struct Spu2AudioOutput::Impl
{
    Spu2FrameRing ring{kRingFrames, kPrebufferFrames, kMaxLatencyFrames, kTargetLatencyFrames};
    bool started = false;
    bool unavailable = false;
#if !defined(PLATFORM_VITA)
    AudioStream stream{};
#endif

    void start()
    {
#if defined(PLATFORM_VITA)
        unavailable = true;
#else
        // The device is opened with the window; until then audio is dropped, like on a muted TV.
        if (!IsAudioDeviceReady())
            return;
        stream = LoadAudioStream(kSpu2SampleRate, 16u, 2u);
        if (!IsAudioStreamValid(stream))
        {
            unavailable = true;
            return;
        }
        g_activeRing.store(&ring, std::memory_order_release);
        SetAudioStreamCallback(stream, &fillHostAudio);
        PlayAudioStream(stream);
        started = true;
#endif
    }

    ~Impl()
    {
#if !defined(PLATFORM_VITA)
        if (started)
        {
            StopAudioStream(stream);
            g_activeRing.store(nullptr, std::memory_order_release);
            UnloadAudioStream(stream);
        }
#endif
    }
};

Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>())
{
}

Spu2AudioOutput::~Spu2AudioOutput() = default;

namespace
{
    // PS2X_AUDIO_CAPTURE=<file.wav> records the SPU2 mix as the runtime produces it, independent
    // of the host device, so audio regressions can be compared offline.
    class Spu2WavCapture
    {
    public:
        Spu2WavCapture()
        {
            const char *path = std::getenv("PS2X_AUDIO_CAPTURE");
            if (!path || !*path)
                return;
            m_file = std::fopen(path, "wb");
            if (!m_file)
            {
                std::fprintf(stderr, "[audio] PS2X_AUDIO_CAPTURE: cannot open '%s' for writing\n", path);
                return;
            }
            writeHeader();
        }

        ~Spu2WavCapture()
        {
            if (m_file)
                std::fclose(m_file);
        }

        void append(const int16_t *samples, size_t frames)
        {
            if (!m_file || frames == 0u)
                return;
            std::fwrite(samples, sizeof(int16_t) * 2u, frames, m_file);
            m_dataBytes += static_cast<uint32_t>(frames * sizeof(int16_t) * 2u);
            // Keep the header valid so a killed process still leaves a playable file.
            writeHeader();
            std::fseek(m_file, 0, SEEK_END);
        }

    private:
        static void put32(uint8_t *p, uint32_t v)
        {
            p[0] = static_cast<uint8_t>(v);
            p[1] = static_cast<uint8_t>(v >> 8u);
            p[2] = static_cast<uint8_t>(v >> 16u);
            p[3] = static_cast<uint8_t>(v >> 24u);
        }

        void writeHeader()
        {
            uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                             16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0,
                             'd', 'a', 't', 'a', 0, 0, 0, 0};
            put32(h + 4, 36u + m_dataBytes);
            put32(h + 24, kSpu2SampleRate);
            put32(h + 28, kSpu2SampleRate * 4u);
            put32(h + 40, m_dataBytes);
            std::fseek(m_file, 0, SEEK_SET);
            std::fwrite(h, 1, sizeof(h), m_file);
        }

        std::FILE *m_file = nullptr;
        uint32_t m_dataBytes = 0u;
    };
}

void Spu2AudioOutput::submit(const int16_t *samples, size_t frames)
{
    static Spu2WavCapture capture;
    capture.append(samples, frames);
    if (!m_impl->started && !m_impl->unavailable)
        m_impl->start();
    if (m_impl->started)
    {
        g_pushedFrames.fetch_add(frames, std::memory_order_relaxed);
        m_impl->ring.push(samples, frames);
    }
}
