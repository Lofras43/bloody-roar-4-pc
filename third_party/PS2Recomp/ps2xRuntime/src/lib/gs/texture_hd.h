#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

// Larger versions of the game's textures, made in the background the first time each one is seen and kept in a folder
// next to the game, so from then on they are there right away. Made from the player's own disc: nothing comes with
// the program but the network that draws them.
class TextureHd
{
public:
    static constexpr int kTimes = 4;
    struct Result
    {
        uint64_t key = 0;
        int width = 0, height = 0;                 // of the largest level
        std::vector<uint32_t> levels[3];           // each half the one before
    };
    explicit TextureHd(std::string folder);
    ~TextureHd();
    // RGBA8. Once for each key.
    void want(uint64_t key, std::vector<uint32_t> pixels, int width, int height, bool wrapU, bool wrapV);
    bool take(Result &out);
    size_t waiting();

    // PS2X_HD (0 or 1); F6 changes it while playing.
    static std::atomic<bool> s_on;

private:
    struct Job
    {
        uint64_t key;
        std::vector<uint32_t> pixels;
        int width, height;
        bool wrapU, wrapV;
        bool made = false; // looked for on disk already
    };
    void work();
    bool load(uint64_t key, int width, int height, std::vector<uint32_t> &out) const;
    void store(uint64_t key, int width, int height, const std::vector<uint32_t> &pixels) const;

    std::string m_folder;
    std::mutex m_mutex;
    std::condition_variable m_ready;
    std::deque<Job> m_jobs, m_slow; // to look for on disk; to make
    std::deque<Result> m_done;
    size_t m_busy = 0;
    std::vector<std::thread> m_threads;
    static std::atomic<bool> s_stop;
};
