#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// Runs the PATH3/VIF1/VU1 stream on a thread of its own, in the order the DMA controller started it. The guest sees
// its transfers finish at once, as it did when they ran inside the DMA start; anything else that touches the
// state behind them (VU1 memory, VIF1 registers, direct GS writes) first waits for the stream with sync().
class GraphicsWorker
{
public:
    enum class Op : uint8_t
    {
        Path3,
        Vif1,
        Drain,
        VBlank,
    };
    struct Item
    {
        Op op = Op::Drain;
        std::vector<uint8_t> data;
    };

    GraphicsWorker() = default;
    ~GraphicsWorker() { stop(); }

    void start(std::function<void(Item &)> execute);
    void stop();
    bool running() const { return m_thread.joinable(); }

    void push(Item &&item);
    void sync();
    // Whether the caller is the worker itself, whose accesses are already in order.
    static bool onWorker() { return s_onWorker; }

private:
    void loop();

    static thread_local bool s_onWorker;
    std::function<void(Item &)> m_execute;
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_ready;
    std::condition_variable m_progress;
    std::deque<Item> m_items;
    size_t m_bytes = 0;
    uint32_t m_vblanks = 0;
    bool m_busy = false;
    bool m_stop = false;
};
