#pragma once

#include "raylib.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

// What the player adds to the game's picture: brightness, a filter, the frame counter. Starts from PS2X_BRIGHTNESS
// (0 to 10), PS2X_FILTER (0 none, 1 vivid, 2 tube television) and PS2X_SHOW_FPS; F3, F4 and F5 change them while
// playing and keep them in the file PS2X_SETTINGS_FILE names.
class HostPicture
{
public:
    void start();
    void stop();
    // Keys, and the speed the counter shows. Once per frame of the window.
    void update(uint64_t vsyncTick);
    // Around drawing the frame, whose size is given in its own and in the window's pixels.
    void begin(float sourceWidth, float sourceHeight, float shownHeight);
    void end();
    // The counter and what a key just changed.
    void overlay() const;
    // What a room of several players shows over the picture, given where that is on the window.
    static inline std::function<void(Rectangle)> s_room;

private:
    void announce(std::string text);
    void keep(const char *name, int value) const;

    Shader m_shader{};
    int m_uSource = -1, m_uShown = -1, m_uGamma = -1, m_uFilter = -1, m_uSmooth = -1;
    int m_brightness = 0, m_filter = 0, m_smooth = 0;
    bool m_counter = false, m_active = false, m_quiet = false;
    double m_rate = 0.0;
    uint64_t m_tick = 0;
    std::chrono::steady_clock::time_point m_since{}, m_until{};
    std::string m_message;
    std::string m_gamepads[4]; // the name of each one there is
};
