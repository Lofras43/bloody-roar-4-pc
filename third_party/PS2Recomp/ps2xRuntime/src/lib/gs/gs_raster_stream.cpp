#include "gs_raster_stream.h"

#include "HostThreads.h"

#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

namespace
{
    // Long enough to bridge the gaps while a frame is being drawn, short enough not to burn a core between frames.
    constexpr uint64_t kSpinCycles = 150000u; // about 50 us

    template <typename Done>
    bool spin(Done &&done)
    {
        const uint64_t start = __rdtsc();
        do
        {
            for (int i = 0; i < 8; ++i)
                _mm_pause();
            if (done())
                return true;
        } while (__rdtsc() - start < kSpinCycles);
        return false;
    }
}

GSRasterStream::GSRasterStream(uint8_t *vram, uint32_t threads) : m_vram(vram), m_count(std::max(1u, threads))
{
    openNext();
    for (uint32_t i = 0; i < m_count; ++i)
        m_threads.emplace_back([this, i]() { loop(i); });
}

GSRasterStream::~GSRasterStream()
{
    sync();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop.store(true);
    }
    m_work.notify_all();
    for (std::thread &thread : m_threads)
        thread.join();
}

void GSRasterStream::openNext()
{
    ++m_serial;
    if (m_serial > kBatches)
        waitCompleted(m_serial - kBatches, Room);
    Batch &b = m_batches[m_serial % kBatches];
    b.primCount = b.stateCount = b.clutCount = 0u;
    b.targetKey = 0u;
    b.frame = b.depth = b.copied = {};
    b.copy = {};
    b.visible.store(0u, std::memory_order_relaxed);
    b.left.store(m_count, std::memory_order_relaxed);
    m_open = &b;
    m_opened.store(m_serial, std::memory_order_seq_cst);
}

void GSRasterStream::begin(uint64_t targetKey)
{
    if (!roomForState() || !roomForPrim() || (m_open->stateCount != 0u && m_open->targetKey != targetKey))
        close();
    m_open->targetKey = targetKey;
}

std::array<uint32_t, 256> &GSRasterStream::addClut(int32_t &index)
{
    index = static_cast<int32_t>(m_open->clutCount);
    return m_open->cluts[m_open->clutCount++];
}

void GSRasterStream::addPrim(const GSVertex *vertices, uint32_t count, int rowBegin, int rowEnd, uint64_t pixels)
{
    Batch &b = *m_open;
    Prim &prim = b.prims[b.primCount];
    for (uint32_t i = 0; i < 3u; ++i)
        prim.vertices[i] = vertices[i < count ? i : count - 1u];
    prim.state = b.stateCount - 1u;
    const uint32_t threads = m_count;
    const uint32_t first = static_cast<uint32_t>(rowBegin) >> GSFast::kRowGroupShift, last = static_cast<uint32_t>(rowEnd) >> GSFast::kRowGroupShift;
    b.rows[b.primCount] = (first % threads) | (std::min(last - first + 1u, 0x7FFFu) << 16u);
    ++b.primCount;
    m_unpublishedPixels += pixels;
    if (++m_unpublished >= kPublishEvery || m_unpublishedPixels >= kPublishPixels)
        publish();
}

void GSRasterStream::publish()
{
    if (m_unpublished == 0u)
        return;
    m_unpublished = 0u;
    m_unpublishedPixels = 0u;
    m_open->visible.store(m_open->primCount, std::memory_order_seq_cst);
    wake();
}

void GSRasterStream::close()
{
    if (m_open->primCount == 0u && !m_open->copy.rows)
    {
        // Nothing to draw: start it over.
        m_open->stateCount = m_open->clutCount = 0u;
        m_open->frame = m_open->depth = m_open->copied = {};
        return;
    }
    m_unpublished = 0u;
    m_unpublishedPixels = 0u;
    m_open->visible.store(m_open->primCount | kClosed, std::memory_order_seq_cst);
    openNext();
    wake();
}

void GSRasterStream::addCopy(Copy copy)
{
    m_open->copy = std::move(copy);
    close();
}

void GSRasterStream::wake()
{
    if (m_sleepers.load(std::memory_order_seq_cst) == 0u)
        return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
    }
    m_work.notify_all();
}

void GSRasterStream::waitCompleted(uint64_t serial, Why why)
{
    if (completed() >= serial)
        return;
    ++m_waits[why];
    if (spin([&]() { return completed() >= serial; }))
        return;
    std::unique_lock<std::mutex> lock(m_mutex);
    m_producerSleeps.store(true, std::memory_order_seq_cst);
    m_done.wait(lock, [&]() { return m_completed.load(std::memory_order_seq_cst) >= serial; });
    m_producerSleeps.store(false, std::memory_order_relaxed);
}

template <typename Clash>
void GSRasterStream::waitWhere(Clash &&clash, Why why)
{
    for (uint64_t serial = m_serial; serial > completed() && serial + kBatches > m_serial; --serial)
    {
        const Batch &b = m_batches[serial % kBatches];
        if (serial == m_serial && b.primCount == 0u)
            continue;
        if (!clash(b))
            continue;
        if (serial == m_serial)
            close();
        waitCompleted(serial, why);
        return;
    }
}

void GSRasterStream::waitPages(const Pages &pages, bool toWrite)
{
    waitWhere([&](const Batch &b)
              { return ((b.frame.pages | b.depth.pages) & pages).any() || (toWrite && (b.copied.pages & pages).any()); }, Read);
}

void GSRasterStream::waitDraw(const Surface &frame, const Surface &depth)
{
    auto clash = [](const Surface &a, const Surface &b) { return a.key != b.key && (a.pages & b.pages).any(); };
    waitWhere([&](const Batch &b)
              { return clash(b.frame, frame) || clash(b.depth, depth) || (b.frame.pages & depth.pages).any() || (b.depth.pages & frame.pages).any() ||
                       clash(b.copied, frame) || (b.copied.pages & depth.pages).any(); }, Draw);
}

void GSRasterStream::markDrawn(const Surface &frame, const Surface &depth)
{
    m_open->frame.key = frame.key;
    m_open->frame.pages |= frame.pages;
    m_open->depth.key = depth.key;
    m_open->depth.pages |= depth.pages;
}

void GSRasterStream::markCopied(const Surface &frame)
{
    m_open->copied = frame;
}

void GSRasterStream::sync()
{
    close();
    waitCompleted(m_serial - 1u, All);
}

void GSRasterStream::drawNow(const GSVertex *vertices, uint32_t count)
{
    GSVertex v[3];
    for (uint32_t i = 0; i < 3u; ++i)
        v[i] = vertices[i < count ? i : count - 1u];
    const State &s = lastState();
    const uint32_t *clut = s.clut >= 0 ? m_open->cluts[static_cast<size_t>(s.clut)].data() : nullptr;
    GSFast::Draw(m_vram, s.depthMemory ? s.depthMemory : m_vram, s.state, v, s.texture, clut, {});
    if (s.scaled.color)
        GSFast::DrawScaled(s.scaled, s.state, v, s.texture, clut, {});
}

void GSRasterStream::loop(uint32_t index)
{
    HostThreads::Register("Raster", HostThreads::Kind::Worker);
    const uint32_t threads = m_count;
    const GSFast::RowOwner owner{index, threads};
    for (uint64_t serial = 1u;; ++serial)
    {
        Batch &b = m_batches[serial % kBatches];
        uint32_t at = 0u;
        for (;;)
        {
            uint32_t visible = 0u;
            auto ready = [&]()
            {
                if (m_opened.load(std::memory_order_seq_cst) < serial)
                    return false;
                visible = b.visible.load(std::memory_order_seq_cst);
                return (visible & ~kClosed) > at || (visible & kClosed) != 0u;
            };
            if (!ready() && !spin(ready))
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_sleepers.fetch_add(1u, std::memory_order_seq_cst);
                m_work.wait(lock, [&]() { return ready() || m_stop.load(std::memory_order_relaxed); });
                m_sleepers.fetch_sub(1u, std::memory_order_relaxed);
                if (!ready())
                    return;
            }
            const uint32_t end = visible & ~kClosed;
            for (; at < end; ++at)
            {
                const uint32_t rows = b.rows[at];
                uint32_t distance = index + threads - (rows & 0xFFFFu);
                distance -= distance >= threads ? threads : 0u;
                if (distance >= rows >> 16u)
                    continue;
                const Prim &prim = b.prims[at];
                const State &s = b.states[prim.state];
                const uint32_t *clut = s.clut >= 0 ? b.cluts[static_cast<size_t>(s.clut)].data() : nullptr;
                if (!s.scaledOnly)
                    GSFast::Draw(m_vram, s.depthMemory ? s.depthMemory : m_vram, s.state, prim.vertices, s.texture, clut, owner);
                if (s.scaled.color)
                    GSFast::DrawScaled(s.scaled, s.state, prim.vertices, s.texture, clut, owner);
            }
            if ((visible & kClosed) != 0u)
                break;
        }
        if (b.copy.rows)
            b.copy.rows(owner);
        if (b.left.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
        {
            if (b.copy.last)
                b.copy.last();
            // Whoever finished the previous batch may still be busy with its copy.
            while (m_completed.load(std::memory_order_acquire) != serial - 1u)
                _mm_pause();
            m_completed.store(serial, std::memory_order_seq_cst);
            if (m_producerSleeps.load(std::memory_order_seq_cst))
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                }
                m_done.notify_all();
            }
        }
    }
}
