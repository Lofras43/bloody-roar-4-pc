#include "runtime/ps2_graphics_worker.h"

#include "HostThreads.h"
#include "ThreadNaming.h"

#include <exception>
#include <iostream>

thread_local bool GraphicsWorker::s_onWorker = false;

namespace
{
    constexpr size_t kMaxBytes = 32u << 20u;
    // Frames the stream may lag behind the guest.
    constexpr uint32_t kMaxVBlanks = 1u;
}

void GraphicsWorker::start(std::function<void(Item &)> execute)
{
    stop();
    m_execute = std::move(execute);
    m_stop = false;
    m_thread = std::thread([this]() { loop(); });
}

void GraphicsWorker::stop()
{
    if (!m_thread.joinable())
        return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_ready.notify_all();
    m_thread.join();
}

void GraphicsWorker::push(Item &&item)
{
    const bool vblank = item.op == Op::VBlank;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_progress.wait(lock, [&]() { return m_stop || (m_bytes < kMaxBytes && (!vblank || m_vblanks <= kMaxVBlanks)); });
        m_bytes += item.data.size();
        m_vblanks += vblank ? 1u : 0u;
        m_items.push_back(std::move(item));
    }
    m_ready.notify_one();
}

void GraphicsWorker::sync()
{
    if (s_onWorker || !m_thread.joinable())
        return;
    std::unique_lock<std::mutex> lock(m_mutex);
    m_progress.wait(lock, [this]() { return m_stop || (m_items.empty() && !m_busy); });
}

void GraphicsWorker::loop()
{
    HostThreads::Register("VU1Thread", HostThreads::Kind::Critical);
    s_onWorker = true;
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;)
    {
        m_ready.wait(lock, [this]() { return m_stop || !m_items.empty(); });
        if (m_items.empty())
            return;
        Item item = std::move(m_items.front());
        m_items.pop_front();
        m_busy = true;
        lock.unlock();
        try
        {
            m_execute(item);
        }
        catch (const std::exception &error)
        {
            std::cerr << "[VIF1] a transfer failed: " << error.what() << std::endl;
        }
        lock.lock();
        m_busy = false;
        m_bytes -= item.data.size();
        m_vblanks -= item.op == Op::VBlank ? 1u : 0u;
        m_progress.notify_all();
    }
}
