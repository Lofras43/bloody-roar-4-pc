#pragma once

#include "gs_fast_raster.h"

#include <array>
#include <atomic>
#include <bitset>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Primitives handed to raster threads as they come, without barriers. Every thread owns every n-th group of rows of
// whatever is drawn and goes through the stream in order at its own pace, so the pixels of a row always see the
// primitives in order. The producer only waits when it needs memory that is still being drawn.
class GSRasterStream
{
public:
    static constexpr uint32_t kPages = 512u;
    using Pages = std::bitset<kPages>;

    struct State
    {
        GSDrawState state;
        GSFast::Texture texture;
        int32_t clut = -1;
        GSFast::ScaledTarget scaled; // no colour plane: only local memory is drawn
        uint8_t *depthMemory = nullptr; // instead of local memory
        bool scaledOnly = false;     // local memory gets it later, if anything needs it
    };
    struct Prim
    {
        GSVertex vertices[3];
        uint32_t state = 0;
    };
    // Runs on every thread for the rows it owns, once everything before it is drawn there; `last` once on the last.
    struct Copy
    {
        std::function<void(const GSFast::RowOwner &)> rows;
        std::function<void()> last;
    };

    GSRasterStream(uint8_t *vram, uint32_t threads);
    ~GSRasterStream();

    uint32_t threads() const { return m_count; }

    // Producer side, one thread.
    // Makes room for a state of this target, starting a new batch if need be: palettes added before are gone then.
    void begin(uint64_t targetKey);
    State &addState() { return m_open->states[m_open->stateCount++]; }
    State &lastState() { return m_open->states[m_open->stateCount - 1u]; }
    bool hasState() const { return m_open->stateCount != 0u; }
    std::array<uint32_t, 256> &addClut(int32_t &index);
    bool hasCluts() const { return m_open->clutCount != 0u; }
    int32_t lastClut() const { return static_cast<int32_t>(m_open->clutCount) - 1; }
    // Whether another primitive (or state and palette) fits before the batch ends.
    bool roomForState() const { return m_open->stateCount < kStates && m_open->clutCount < kCluts; }
    bool roomForPrim() const { return m_open->primCount < kPrims; }
    void addPrim(const GSVertex *vertices, uint32_t count, int rowBegin, int rowEnd, uint64_t pixels);
    void addCopy(Copy copy);
    // Memory of one layout: rows of the same surface always belong to the same thread.
    struct Surface
    {
        uint64_t key = 0;
        Pages pages;
    };
    void markDrawn(const Surface &frame, const Surface &depth);
    void markCopied(const Surface &frame);
    // Waits for whatever outstanding use of these pages the row ownership does not keep in order.
    void waitDraw(const Surface &frame, const Surface &depth);

    // Lets the threads see everything added so far.
    void publish();
    // Ends the current batch.
    void close();
    // Serial of the batch being filled; those up to completed() are drawn.
    uint64_t serial() const { return m_serial; }
    uint64_t completed() const { return m_completed.load(std::memory_order_acquire); }
    // Waits until nothing outstanding writes any of these pages (nor, with `toWrite`, reads them).
    void waitPages(const Pages &pages, bool toWrite = false);
    void sync();
    void waitSerial(uint64_t serial) { waitCompleted(serial, Frame); }
    // Draws a primitive with the last state here and now; everything before it has to be finished.
    void drawNow(const GSVertex *vertices, uint32_t count);
    // How often the producer waited: for room, for memory being drawn over, read or uploaded to, for a frame, for all.
    enum Why { Room, Draw, Read, Frame, All, WhyCount };
    const std::array<uint64_t, WhyCount> &waits() const { return m_waits; }

private:
    static constexpr uint32_t kPrims = 8192u, kStates = 1024u, kCluts = 256u, kBatches = 16u;
    static constexpr uint32_t kPublishEvery = 256u;
    static constexpr uint64_t kPublishPixels = 1u << 16u;

    struct Batch
    {
        std::unique_ptr<State[]> states{new State[kStates]};
        std::unique_ptr<Prim[]> prims{new Prim[kPrims]};
        std::unique_ptr<uint32_t[]> rows{new uint32_t[kPrims]}; // first owner | groups << 16
        std::unique_ptr<std::array<uint32_t, 256>[]> cluts{new std::array<uint32_t, 256>[kCluts]};
        uint32_t primCount = 0, stateCount = 0, clutCount = 0;
        uint64_t targetKey = 0;
        Surface frame, depth, copied;
        Copy copy;
        // Primitives the threads may read; the top bit says there will be no more.
        std::atomic<uint32_t> visible{0u};
        std::atomic<uint32_t> left{0u};
    };
    static constexpr uint32_t kClosed = 0x80000000u;

    template <typename Clash>
    void waitWhere(Clash &&clash, Why why);
    void openNext();
    void wake();
    void waitCompleted(uint64_t serial, Why why);
    void loop(uint32_t index);

    uint8_t *m_vram = nullptr;
    uint32_t m_count = 1;
    std::array<Batch, kBatches> m_batches;
    Batch *m_open = nullptr;
    uint64_t m_serial = 0;
    uint32_t m_unpublished = 0;
    uint64_t m_unpublishedPixels = 0;
    std::array<uint64_t, WhyCount> m_waits{};
    std::atomic<uint64_t> m_opened{0u}; // serial of the newest batch the threads may enter
    std::atomic<uint64_t> m_completed{0u};
    std::atomic<uint32_t> m_sleepers{0u};
    std::atomic<bool> m_producerSleeps{false};
    std::atomic<bool> m_stop{false};
    std::mutex m_mutex;
    std::condition_variable m_work, m_done;
    std::vector<std::thread> m_threads;
};
