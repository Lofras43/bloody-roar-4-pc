#pragma once

#include "NetSession.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Whole sessions kept as the buttons that were pressed, a few kilobytes each. The game computes the same from them
// again (see NetSession), so one is watched by playing it: up to the fight that was asked for without drawing, which
// goes several times as fast.
namespace Replay
{
    struct Fight
    {
        uint64_t from = 0, to = 0; // blanks; `to` 0 when it never ended
        int people[2] = {-1, -1};  // in `names`; -1 for the machine or unknown
        int winner = -1;           // side; 2 for a draw
    };
    struct Session
    {
        std::filesystem::path file;
        std::string version;
        int64_t when = 0;   // seconds since 1970
        uint64_t blanks = 0;
        bool room = false;
        std::vector<std::string> names;
        std::vector<Fight> fights;
        bool usable = false; // made by this very version
    };

    // ---- For the menu ----
    std::vector<Session> list(const std::filesystem::path &folder); // the newest first
    bool open(const std::filesystem::path &file, int fight, const std::filesystem::path &scratch);
    // Sessions from now on are kept in `folder`, the last `most` of them.
    void keep(const std::filesystem::path &folder, int most);

    // ---- For NetSession, on the game's thread ----
    struct Start
    {
        int64_t epoch = 0;
        bool all = false, wide = false, room = false;
        std::vector<std::string> names;
        std::vector<uint8_t> cards;
    };
    bool recording(); // or about to
    void begin(const Start &start);
    void blank(uint64_t tick, const std::array<NetSession::Pad, 2> &pads, const uint8_t *ram, size_t ramSize, const std::array<int, 2> &seats);
    void end();

    bool playing();
    const Start &played();
    std::array<NetSession::Pad, 2> pads(uint64_t tick);

    // ---- For anybody ----
    // Getting to the fight: nothing has to be drawn nor heard, and no time passes between blanks.
    bool skipping();
    void next(); // on to the following fight
    struct Status
    {
        bool playing = false, skipping = false, over = false;
        int fight = 0, fights = 0;
        float progress = 0.0f; // while skipping
    };
    Status status();
}
