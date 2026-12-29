#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace launcher
{
    extern const unsigned char kDisplayFont[], kLabelFont[], kTextFont[];
    extern const int kDisplayFontSize, kLabelFontSize, kTextFontSize;

    // ---- Music and pictures (media.cpp) ----
    struct Media
    {
        const unsigned char *data;
        size_t size;
    };
    Media menuMusic();
    Media roomMusic();
    Media victoryMusic();
    Media backdropFrames(); // how many, the size of each, then as many JPEG pictures; 12 a second, over and over
    std::vector<uint8_t> decodeFrame(const unsigned char *data, size_t size, int &width, int &height); // RGB

    // ---- Who plays (avatars.cpp, portrait.cpp) ----
    struct Avatar
    {
        const char *name; // in ajustes.ini
        const unsigned char *data;
        size_t size;
    };
    constexpr int kAvatarCount = 9;
    extern const Avatar kAvatars[kAvatarCount];
    constexpr int kPortraitSize = 192;
    // Any PNG, JPG or BMP as kPortraitSize pixels square of RGB: the middle of it, the right way up. Empty when it is not one.
    std::vector<uint8_t> loadPortrait(const std::filesystem::path &file);
    std::vector<uint8_t> decodePortrait(const unsigned char *data, size_t size);
    std::vector<uint8_t> shrinkPortrait(const std::vector<uint8_t> &rgb, int from, int to);

    constexpr const char *kBootFile = "SLUS_207.95";

    // ---- What the system does differently (platform.cpp) ----
    std::filesystem::path programDirectory();
    void setEnvironment(const char *name, const char *value); // null removes it
    bool canPickFile();
    std::filesystem::path pickDiscImage(void *window); // empty when cancelled
    std::filesystem::path pickPicture(void *window);
    std::string utf8(const std::filesystem::path &path);
    std::filesystem::path fromUtf8(const std::string &text);

    // Runs a program without a window until it ends, handing over each line it says; `carryOn` is asked all the time and
    // false ends it, and all it started. The code it returned, or -1 when it could not be started or was ended.
    int runQuietly(const std::filesystem::path &program, const std::vector<std::filesystem::path> &arguments,
                   const std::function<void(const std::string &)> &line, const std::function<bool()> &carryOn);

    // ---- The game on disk (installer.cpp) ----
    bool copied(const std::filesystem::path &game);    // the disc's files are there
    bool installed(const std::filesystem::path &game); // and the program made from them, where that is separate
    // Disc images near the program.
    std::vector<std::filesystem::path> findDiscImages(const std::filesystem::path &root);

    class Installer
    {
    public:
        ~Installer();
        // Without an image, only prepares the game that is already copied. `kit` is the folder of ps2xPrepare.
        void start(const std::filesystem::path &image, const std::filesystem::path &game, const std::filesystem::path &kit);
        void cancel() { m_cancel = true; }
        bool running() const { return m_running; }
        float progress() const { return m_total ? static_cast<float>(static_cast<double>(m_done) / static_cast<double>(m_total)) : 0.0f; }
        bool preparing() const { return m_preparing; }
        // Minutes left of the preparation, rounded up; 0 while it is too early to tell.
        int minutesLeft() const;
        // Empty until it ends; then why it failed, or "" with finished() true.
        bool finished() const { return m_finished; }
        std::string error();

    private:
        bool copy(const std::filesystem::path &image, const std::filesystem::path &game);
        void prepare(const std::filesystem::path &game, const std::filesystem::path &kit);
        void fail(const std::string &why);
        std::thread m_thread;
        std::atomic<bool> m_running{false}, m_finished{false}, m_cancel{false}, m_preparing{false};
        std::atomic<int64_t> m_began{0}; // of the preparation, in milliseconds of the steady clock
        std::atomic<uint64_t> m_done{0}, m_total{0};
        std::mutex m_mutex;
        std::string m_error;
    };
}
