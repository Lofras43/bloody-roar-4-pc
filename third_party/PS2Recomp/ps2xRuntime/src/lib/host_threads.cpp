#include "HostThreads.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <time.h>
#endif
#if !defined(_WIN32)
#include "ThreadNaming.h" // declares parts of windows.h by itself
#endif

namespace
{
    struct Layout
    {
        uint64_t critical = 0, workers = 0; // logical processors; 0: anywhere
        uint32_t workerThreads = 1;
    };

    uint32_t countBits(uint64_t v)
    {
        uint32_t n = 0;
        for (; v != 0u; v &= v - 1u)
            ++n;
        return n;
    }

    const Layout &layout()
    {
        static const Layout result = []()
        {
            Layout l;
            const uint32_t logical = std::max(1u, std::thread::hardware_concurrency());
            l.workerThreads = std::clamp(logical > 2u ? logical - 2u : 1u, 1u, 8u);
#if defined(_WIN32)
            DWORD bytes = 0;
            GetLogicalProcessorInformation(nullptr, &bytes);
            std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(bytes / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION) + 1u);
            bytes = static_cast<DWORD>(info.size() * sizeof(info[0]));
            std::vector<uint64_t> cores;
            if (GetLogicalProcessorInformation(info.data(), &bytes))
                for (size_t i = 0; i < bytes / sizeof(info[0]); ++i)
                    if (info[i].Relationship == RelationProcessorCore)
                        cores.push_back(static_cast<uint64_t>(info[i].ProcessorMask));
            // Core 0 stays with the window, the sound and the system.
            if (cores.size() >= 8u && logical <= 64u && std::getenv("PS2X_NO_AFFINITY") == nullptr)
            {
                l.critical = cores[1] | cores[2] | cores[3];
                for (size_t i = 4; i < cores.size(); ++i)
                    l.workers |= cores[i];
                l.workerThreads = std::min(16u, countBits(l.workers));
            }
#endif
            if (const char *value = std::getenv("PS2X_GS_THREADS"))
                l.workerThreads = static_cast<uint32_t>(std::clamp(std::atoi(value), 1, 32));
            return l;
        }();
        return result;
    }

    struct Entry
    {
        std::string name;
#if defined(_WIN32)
        HANDLE handle = nullptr;
#elif defined(__linux__)
        clockid_t clock{};
#endif
        double last = 0.0, lastBusiest = 0.0;
        bool gone = false;
    };

    double processorSeconds(Entry &e)
    {
#if defined(_WIN32)
        FILETIME created, exited, kernel, user;
        if (!GetThreadTimes(e.handle, &created, &exited, &kernel, &user))
            return e.last;
        auto ticks = [](const FILETIME &t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32u) | t.dwLowDateTime; };
        return static_cast<double>(ticks(kernel) + ticks(user)) * 1.0e-7;
#elif defined(__linux__)
        timespec t{};
        if (clock_gettime(e.clock, &t) != 0)
        {
            e.gone = true;
            return e.last;
        }
        return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1.0e-9;
#else
        return e.last;
#endif
    }

    std::mutex g_mutex;
    std::vector<Entry> g_threads;
}

void HostThreads::Register(const char *name, Kind kind)
{
#if defined(_WIN32)
    using SetDescription = HRESULT(WINAPI *)(HANDLE, PCWSTR);
    if (const HMODULE kernel = GetModuleHandleA("kernel32.dll"))
        if (const auto set = reinterpret_cast<SetDescription>(reinterpret_cast<void *>(GetProcAddress(kernel, "SetThreadDescription"))))
            set(GetCurrentThread(), std::wstring(name, name + std::char_traits<char>::length(name)).c_str());
#else
    ThreadNaming::SetCurrentThreadName(name);
#endif
    Entry e;
    e.name = name;
#if defined(_WIN32)
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &e.handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    const uint64_t mask = kind == Kind::Critical ? layout().critical : kind == Kind::Worker ? layout().workers : 0u;
    if (mask != 0u)
        SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(mask));
    if (kind != Kind::Worker)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#elif defined(__linux__)
    (void)kind;
    pthread_getcpuclockid(pthread_self(), &e.clock);
#else
    (void)kind;
#endif
    e.last = processorSeconds(e);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_threads.push_back(std::move(e));
}

uint32_t HostThreads::WorkerThreads()
{
    return layout().workerThreads;
}

std::string HostThreads::Usage()
{
    static auto since = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::max(0.001, std::chrono::duration<double>(now - since).count());
    since = now;
    std::lock_guard<std::mutex> lock(g_mutex);
    struct Group
    {
        std::string name;
        double sum = 0.0, most = 0.0;
        int count = 0;
    };
    std::vector<Group> groups;
    for (Entry &e : g_threads)
    {
        if (e.gone)
            continue;
        const double total = processorSeconds(e), used = total - e.last;
        e.last = total;
        auto at = std::find_if(groups.begin(), groups.end(), [&](const Group &g) { return g.name == e.name; });
        if (at == groups.end())
            at = groups.insert(groups.end(), Group{e.name});
        at->sum += used;
        at->most = std::max(at->most, used);
        ++at->count;
    }
    std::string out;
    for (const Group &g : groups)
    {
        char text[96];
        if (g.count == 1)
            std::snprintf(text, sizeof(text), " %s=%.0f%%", g.name.c_str(), g.sum / elapsed * 100.0);
        else
            std::snprintf(text, sizeof(text), " %sx%d=%.0f%%(most %.0f%%)", g.name.c_str(), g.count, g.sum / elapsed * 100.0 / g.count, g.most / elapsed * 100.0);
        out += text;
    }
    return out;
}

double HostThreads::Busiest(const char *name)
{
    static auto since = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::max(0.001, std::chrono::duration<double>(now - since).count());
    since = now;
    double most = 0.0;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Entry &e : g_threads)
    {
        if (e.gone || e.name != name)
            continue;
        const double total = processorSeconds(e);
        most = std::max(most, total - e.lastBusiest);
        e.lastBusiest = total;
    }
    return most / elapsed;
}

void HostThreads::KeepFullSpeed()
{
#if defined(_WIN32)
    // ProcessPowerThrottling: neither slower clocks nor coarse timers when the window loses the focus.
    struct State
    {
        ULONG version, control, state;
    } state{1u, 1u | 4u, 0u};
    using SetInformation = BOOL(WINAPI *)(HANDLE, int, void *, DWORD);
    if (const HMODULE kernel = GetModuleHandleA("kernel32.dll"))
        if (const auto set = reinterpret_cast<SetInformation>(reinterpret_cast<void *>(GetProcAddress(kernel, "SetProcessInformation"))))
            set(GetCurrentProcess(), 4, &state, sizeof(state));
#endif
}
