#pragma once

#include <cstdint>
#include <string>

// Where the runtime's threads run. On a processor with cores to spare, the threads everything else waits for get
// physical cores of their own, and the raster threads the rest: sharing a core costs either a third of its speed.
namespace HostThreads
{
    enum class Kind : uint8_t
    {
        Critical, // guest code, VU1, GS front end
        Worker,   // raster threads
        Other,
    };

    // Names the calling thread, places it and counts its processor time from here on.
    void Register(const char *name, Kind kind);
    // Raster threads that suit this machine.
    uint32_t WorkerThreads();
    // Processor time since the last call, per name, as "name=percent" of one core.
    std::string Usage();
    // Share of a core the busiest thread with this name used since the last call with it, 0 to 1.
    double Busiest(const char *name);
    // Keeps Windows from saving power on this process.
    void KeepFullSpeed();
}
