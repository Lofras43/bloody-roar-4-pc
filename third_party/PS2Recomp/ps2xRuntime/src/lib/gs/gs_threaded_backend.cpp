#include "runtime/gs/gs_threaded_backend.h"

#include "HostThreads.h"
#include "ThreadNaming.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

// Everything that changes GS state goes through one byte stream, in order. Reads wait until the stream is empty.
class GSThreadedBackend final : public GSRasterBackend
{
public:
    GSThreadedBackend(GSRegisters &registers, std::unique_ptr<GSCpuBackend> cpu) : m_registers(registers)
    {
        m_cpu = cpu.get();
        m_cpu->SetBehind([this]() { return m_done.load(std::memory_order_acquire) != m_sent.load(std::memory_order_acquire); });
        m_front.setRasterBackend(std::move(cpu));
        m_lastVSync = m_registers.vsyncTick.load(std::memory_order_acquire);
        m_chunk.reserve(kChunkBytes + kChunkSlack);
        m_thread = std::thread([this]() { loop(); });
    }

    ~GSThreadedBackend() override
    {
        {
            std::lock_guard<std::mutex> lock(m_producer);
            publish();
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_ready.notify_all();
        m_thread.join();
    }

    void Initialize(uint8_t *vram, uint32_t size) override
    {
        drain();
        m_front.init(vram, size, &m_registers);
    }
    void Reset() override
    {
        drain();
        m_front.reset();
    }

    bool UsesRawCommands() const override { return true; }

    bool UseMarkedVBlanks() override
    {
        std::lock_guard<std::mutex> lock(m_producer);
        m_markedVBlanks = true;
        m_cpu->UseFrameQueue();
        return true;
    }
    void MarkVBlank(const GSPresentationRequest &display) override
    {
        std::lock_guard<std::mutex> lock(m_producer);
        put(Kind::Capture, 0u, &display, sizeof(display));
        publish(true);
    }

    bool WaitFrame(GSFrameQueue &out, std::chrono::microseconds wait) override
    {
        if (!m_markedVBlanks)
            return false;
        m_cpu->WaitCapturedFrame(out, wait);
        return true;
    }
    void SkipFrames(uint32_t keep) override { m_cpu->SkipFrames(keep); }
    int SetScale(int scale) override { return m_cpu->SetScale(scale); }

    void ProcessGIF(uint32_t path, const uint8_t *data, uint32_t size) override
    {
        if (data && size)
            append(Kind::Gif, path, data, size);
    }
    void WriteRegisterRaw(uint8_t address, uint64_t value) override
    {
        // Compatibility aliases used by native stubs for registers the CPU writes directly.
        switch (address)
        {
        case 0x59:
            m_registers.writeDisplayFramebuffer(0, value);
            return;
        case 0x5a:
            m_registers.display1 = value;
            return;
        case 0x5b:
            m_registers.writeDisplayFramebuffer(1, value);
            return;
        case 0x5c:
            m_registers.display2 = value;
            return;
        case 0x5f:
            m_registers.bgcolor = value;
            return;
        default:
            break;
        }
        append(Kind::Register, address, reinterpret_cast<const uint8_t *>(&value), sizeof(value));
    }
    void ReadRegisterState(GSDebugSnapshot &out) const override
    {
        const GSDebugSnapshot inner = m_front.getDebugSnapshot();
        const GSDebugSnapshot outer = out;
        out = inner;
        out.hostPresentationWidth = outer.hostPresentationWidth;
        out.hostPresentationHeight = outer.hostPresentationHeight;
        out.hostPresentationDisplayFbp = outer.hostPresentationDisplayFbp;
        out.hostPresentationSourceFbp = outer.hostPresentationSourceFbp;
        out.hostPresentationUsedPreferred = outer.hostPresentationUsedPreferred;
        out.hasHostPresentationFrame = outer.hasHostPresentationFrame;
    }

    void Submit(const GSPrimitiveBatch &) override {}
    void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override {}
    void BeginTransfer(const GSTransferCommand &) override {}
    void UploadImage(const uint8_t *data, uint32_t size) override
    {
        if (data && size)
            append(Kind::Image, 0u, data, size);
    }

    void Flush() override
    {
        std::lock_guard<std::mutex> lock(m_producer);
        publish();
    }
    void TextureFlush() override { WriteRegisterRaw(GS_REG_TEXFLUSH, 0u); }
    void Sync(GSSyncReason reason) override
    {
        // Presentation shows the last complete frame; waiting for the backlog would only stall the window.
        if (reason != GSSyncReason::Presentation)
            drain(reason == GSSyncReason::DebugReadback);
    }
    PresentationFrame Present(const GSPresentationRequest &request) override
    {
        GSPresentationRequest shown = request;
        {
            // The display can name a buffer whose contents came from elsewhere (see preferred source).
            std::lock_guard<std::mutex> lock(m_presentMutex);
            shown.preferredSource = m_preferredSource;
            shown.preferredDestFbp = m_preferredDestFbp;
            shown.hasPreferredSource = m_hasPreferredSource;
        }
        return m_cpu->Present(shown);
    }

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
    {
        const uint8_t psm = context.frame.psm;
        struct
        {
            GSContext context;
            uint32_t rgba;
        } payload{context, rgba};
        append(Kind::Clear, 0u, reinterpret_cast<const uint8_t *>(&payload), sizeof(payload));
        return context.frame.fbw != 0u && (psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S);
    }
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
    {
        drain(true);
        return m_cpu->ConsumeLocalToHostBytes(dst, maxBytes);
    }
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
    {
        const_cast<GSThreadedBackend *>(this)->drain(true);
        return m_cpu->ReadVram(psm, base, bw, x, y);
    }
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
    {
        const uint32_t args[6] = {psm, base, bw, x, y, value};
        append(Kind::WriteVram, 0u, reinterpret_cast<const uint8_t *>(args), sizeof(args));
    }
    void SnapshotVram(std::vector<uint8_t> &out) const override
    {
        const_cast<GSThreadedBackend *>(this)->drain(true);
        m_cpu->SnapshotVram(out);
    }
    GSTransferSnapshot GetTransferSnapshot() const override { return m_cpu->GetTransferSnapshot(); }

private:
    enum class Kind : uint32_t
    {
        Gif,
        Register,
        Image,
        Clear,
        WriteVram,
        Capture,
        ReadBack,
    };
    struct Header
    {
        Kind kind;
        uint32_t arg;
        uint32_t size;
        uint32_t pad;
    };
    static constexpr size_t kChunkBytes = 64u * 1024u;
    static constexpr size_t kChunkSlack = 16u * 1024u;
    // Smaller chunks go out early only when the thread has nothing to do.
    static constexpr size_t kEagerBytes = 8u * 1024u;
    static constexpr size_t kMaxChunks = 256u;
    // Vblanks the drawing may lag behind the game before the game waits.
    static constexpr uint32_t kMaxFrames = 1u;

    void put(Kind kind, uint32_t arg, const void *data, uint32_t size)
    {
        const Header header{kind, arg, size, 0u};
        static constexpr uint8_t kZeros[16] = {};
        const uint8_t *head = reinterpret_cast<const uint8_t *>(&header);
        const uint8_t *bytes = static_cast<const uint8_t *>(data);
        m_chunk.insert(m_chunk.end(), head, head + sizeof(header));
        m_chunk.insert(m_chunk.end(), bytes, bytes + size);
        m_chunk.insert(m_chunk.end(), kZeros, kZeros + ((16u - (size & 15u)) & 15u));
    }

    void append(Kind kind, uint32_t arg, const uint8_t *data, uint32_t size)
    {
        std::lock_guard<std::mutex> lock(m_producer);
        // Nothing arrived since the vblank, so this place in the stream is the vblank itself.
        const uint64_t tick = m_registers.vsyncTick.load(std::memory_order_acquire);
        if (!m_markedVBlanks && tick != m_lastVSync)
        {
            m_lastVSync = tick;
            GSPresentationRequest display{};
            display.pmode = m_registers.pmode;
            display.smode2 = m_registers.smode2;
            display.dispfb1 = m_registers.dispfb1;
            display.display1 = m_registers.display1;
            display.dispfb2 = m_registers.dispfb2;
            display.display2 = m_registers.display2;
            display.bgcolor = m_registers.bgcolor;
            display.vsyncTick = tick;
            put(Kind::Capture, 0u, &display, sizeof(display));
            publish(true);
        }
        put(kind, arg, data, size);
        if (m_chunk.size() >= kChunkBytes || (m_chunk.size() >= kEagerBytes && m_idle.load(std::memory_order_relaxed)))
            publish();
    }

    // Hands the current chunk over. The caller holds m_producer.
    void publish(bool frame = false)
    {
        if (m_chunk.empty())
            return;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_progress.wait(lock, [this]() { return m_chunks.size() < kMaxChunks && m_framesQueued <= kMaxFrames; });
            m_framesQueued += frame ? 1u : 0u;
            m_chunks.push_back({std::move(m_chunk), frame});
            m_sent.fetch_add(1u, std::memory_order_release);
            if (!m_spare.empty())
            {
                m_chunk = std::move(m_spare.back());
                m_spare.pop_back();
            }
        }
        m_ready.notify_one();
        m_chunk.clear();
        m_chunk.reserve(kChunkBytes + kChunkSlack);
    }

    // With `memory`, local memory then has everything drawn so far.
    void drain(bool memory = false)
    {
        std::lock_guard<std::mutex> producer(m_producer);
        if (memory)
            put(Kind::ReadBack, 0u, nullptr, 0u);
        publish();
        const uint64_t target = m_sent.load(std::memory_order_acquire);
        std::unique_lock<std::mutex> lock(m_mutex);
        m_progress.wait(lock, [this, target]() { return m_done.load(std::memory_order_acquire) >= target; });
    }

    void loop()
    {
        HostThreads::Register("GSThread", HostThreads::Kind::Critical);
        // PS2X_GS_RECORD=<file> keeps everything the game sends; PS2X_GS_REPLAY=<file> draws that instead, to compare
        // the ways of drawing on the same frames.
        const char *recordTo = std::getenv("PS2X_GS_RECORD"), *replay = std::getenv("PS2X_GS_REPLAY");
        std::FILE *record = recordTo ? std::fopen(recordTo, "wb") : nullptr;
        for (;;)
        {
            Chunk chunk;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                if (m_chunks.empty() && !m_stop)
                {
                    m_idle.store(true, std::memory_order_relaxed);
                    lock.unlock();
                    // Out of input: get the workers going on what is there.
                    m_cpu->DrawPendingIfWorthwhile();
                    lock.lock();
                    m_ready.wait(lock, [this]() { return m_stop || !m_chunks.empty(); });
                    m_idle.store(false, std::memory_order_relaxed);
                }
                if (m_chunks.empty())
                    return;
                chunk = std::move(m_chunks.front());
                m_chunks.pop_front();
            }
            if (record)
            {
                const uint64_t size = chunk.bytes.size();
                std::fwrite(&size, sizeof(size), 1u, record);
                std::fwrite(chunk.bytes.data(), 1u, chunk.bytes.size(), record);
            }
            if (replay)
                replayFile(replay);
            try
            {
                execute(chunk.bytes);
            }
            catch (const std::exception &error)
            {
                std::cerr << "[GS] a packet failed on the GS thread: " << error.what() << std::endl;
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_done.fetch_add(1u, std::memory_order_release);
                m_framesQueued -= chunk.frame ? 1u : 0u;
                if (m_spare.size() < 16u)
                    m_spare.push_back(std::move(chunk.bytes));
            }
            m_progress.notify_all();
        }
    }

    // Saves every PS2X_GS_REPLAY_EVERY-th frame from PS2X_GS_REPLAY_FROM on as <PS2X_GS_REPLAY_OUT>NNNNN.ppm and leaves.
    [[noreturn]] void replayFile(const char *name)
    {
        std::FILE *file = std::fopen(name, "rb");
        auto number = [](const char *setting, unsigned fallback)
        { const char *v = std::getenv(setting); return v ? static_cast<unsigned>(std::atoi(v)) : fallback; };
        const unsigned every = std::max(1u, number("PS2X_GS_REPLAY_EVERY", 60u)), from = number("PS2X_GS_REPLAY_FROM", 0u), to = number("PS2X_GS_REPLAY_TO", ~0u);
        const char *out = std::getenv("PS2X_GS_REPLAY_OUT");
        unsigned frames = 0;
        uint64_t size = 0;
        std::vector<uint8_t> bytes;
        const auto start = std::chrono::steady_clock::now();
        while (file && frames < to && std::fread(&size, sizeof(size), 1u, file) == 1u)
        {
            bytes.resize(size);
            if (std::fread(bytes.data(), 1u, size, file) != size)
                break;
            m_replayed = 0u;
            execute(bytes);
            if (m_replayed == 0u)
                continue;
            ++frames;
            if (!out || frames < from || frames % every != 0u)
                continue;
            std::vector<uint8_t> vram;
            m_cpu->SnapshotVram(vram);
            const uint32_t fbp = static_cast<uint32_t>(m_replayDisplay & 0x1FFu), fbw = static_cast<uint32_t>((m_replayDisplay >> 9u) & 63u);
            char path[512];
            std::snprintf(path, sizeof(path), "%s%05u.ppm", out, frames);
            if (std::FILE *picture = std::fopen(path, "wb"))
            {
                std::fprintf(picture, "P6\n%u 448\n255\n", fbw * 64u);
                for (uint32_t y = 0; y < 448u; ++y)
                    for (uint32_t x = 0; x < fbw * 64u; ++x)
                    {
                        const uint32_t pixel = m_cpu->ReadVram(GS_PSM_CT32, fbp * 32u, fbw, x, y);
                        std::fwrite(&pixel, 1u, 3u, picture);
                    }
                std::fclose(picture);
            }
        }
        std::fprintf(stderr, "[replay] %u frames in %.1f s\n", frames, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        std::_Exit(0);
    }

    void execute(const std::vector<uint8_t> &bytes)
    {
        for (size_t at = 0; at + sizeof(Header) <= bytes.size();)
        {
            Header header;
            std::memcpy(&header, bytes.data() + at, sizeof(header));
            const uint8_t *data = bytes.data() + at + sizeof(header);
            at += sizeof(header) + ((static_cast<size_t>(header.size) + 15u) & ~size_t{15u});
            switch (header.kind)
            {
            case Kind::Gif:
                m_front.processGIFPacket(data, header.size, header.arg);
                break;
            case Kind::Register:
            {
                uint64_t value;
                std::memcpy(&value, data, sizeof(value));
                m_front.writeRegister(static_cast<uint8_t>(header.arg), value);
                break;
            }
            case Kind::Image:
            {
                std::lock_guard<std::recursive_mutex> lock(m_front.m_stateMutex);
                m_front.processImageData(data, header.size);
                break;
            }
            case Kind::Clear:
            {
                GSContext context;
                uint32_t rgba;
                std::memcpy(static_cast<void *>(&context), data, sizeof(context));
                std::memcpy(&rgba, data + sizeof(context), sizeof(rgba));
                m_cpu->ClearFramebuffer(context, rgba);
                break;
            }
            case Kind::WriteVram:
            {
                uint32_t args[6];
                std::memcpy(args, data, sizeof(args));
                m_cpu->WriteVram(args[0], args[1], args[2], args[3], args[4], args[5]);
                break;
            }
            case Kind::ReadBack:
                // Only this thread can get back what the GPU drew.
                m_cpu->Sync(GSSyncReason::DebugReadback);
                break;
            case Kind::Capture:
            {
                GSPresentationRequest display;
                std::memcpy(static_cast<void *>(&display), data, sizeof(display));
                {
                    std::lock_guard<std::mutex> lock(m_presentMutex);
                    m_preferredSource = m_front.m_preferredDisplaySourceFrame;
                    m_preferredDestFbp = m_front.m_preferredDisplayDestFbp;
                    m_hasPreferredSource = m_front.m_hasPreferredDisplaySource;
                }
                display.hasPreferredSource = m_front.m_hasPreferredDisplaySource;
                m_cpu->CaptureFrame(display);
                ++m_replayed;
                m_replayDisplay = (display.pmode & 1u) != 0u ? display.dispfb1 : display.dispfb2;
                break;
            }
            }
        }
    }

    struct Chunk
    {
        std::vector<uint8_t> bytes;
        bool frame = false;
    };

    GSRegisters &m_registers;
    GS m_front;
    GSCpuBackend *m_cpu = nullptr;

    std::mutex m_producer;
    std::vector<uint8_t> m_chunk;
    uint64_t m_lastVSync = 0;
    std::atomic<bool> m_markedVBlanks{false};

    std::mutex m_mutex;
    std::condition_variable m_ready;
    std::condition_variable m_progress;
    std::deque<Chunk> m_chunks;
    std::vector<std::vector<uint8_t>> m_spare;
    uint32_t m_framesQueued = 0;
    bool m_stop = false;
    std::atomic<uint64_t> m_sent{0};
    std::atomic<uint64_t> m_done{0};
    std::atomic<bool> m_idle{false};

    uint32_t m_replayed = 0;
    uint64_t m_replayDisplay = 0;

    std::mutex m_presentMutex;
    GSFrameReg m_preferredSource{};
    uint32_t m_preferredDestFbp = 0;
    bool m_hasPreferredSource = false;

    std::thread m_thread;
};

std::unique_ptr<GSRasterBackend> CreateThreadedCpuGSBackend(GSRegisters &registers)
{
    return std::make_unique<GSThreadedBackend>(registers, std::make_unique<GSCpuBackend>());
}

std::unique_ptr<GSRasterBackend> CreateOpenGLGSBackend(GSRegisters &registers)
{
    auto drawing = std::make_unique<GSCpuBackend>();
    if (!drawing->UseOpenGL())
        return nullptr;
    return std::make_unique<GSThreadedBackend>(registers, std::move(drawing));
}
