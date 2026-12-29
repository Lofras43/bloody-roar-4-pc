#pragma once

#include <array>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

// Several copies of the game that play as one. Each runs all of it and only the buttons travel: all apply the same ones
// at the same vertical blank, so nothing the game computes may depend on the machine. Whatever would (the date, the
// contents of the memory cards, when an event is delivered) comes from here while a session is active.
//
// A room holds up to kRoom people. Two are seated, that is, their buttons reach the game; the rest watch the very same
// game and wait in line. Whoever loses a fight goes to the end of the line and the next one takes the seat: every
// machine sees the fight end at the same blank, so all agree on it without asking.
//
// Setting up happens on the menu's thread, before the game starts; from then on everything but status() and people()
// belongs to the game's thread.
namespace NetSession
{
    constexpr uint16_t kDefaultPort = 27420;
    constexpr int kRoom = 6;
    using Pad = std::array<uint8_t, 6>; // buttons (active low), right stick, left stick

    // ---- Setting up ----
    enum class Stage
    {
        Idle,
        Connecting, // looking for the host
        Room,       // in it, until the host starts
        Ready,      // start the game
        Failed,
    };
    constexpr int kPortrait = 96; // pixels each way
    struct Player
    {
        std::string name;              // UTF-8
        std::vector<uint8_t> portrait; // kPortrait * kPortrait RGB, or empty
    };
    struct Member
    {
        int id = 0; // never given to anybody else
        Player player;
        bool me = false, host = false;
        bool known = false; // the player is here
        bool ready = false; // has everything the game needs
        int ping = 0;       // milliseconds, to the host
    };
    void setPlayer(const Player &player); // before host() or join()
    void setUnlocked(bool everybody);     // every fighter can be chosen; in a room, as the host has it
    bool unlocked();
    void setWide(bool wide); // the fights in 16:9; in a room, as the host has it
    bool wide();
    // The game is about to start, with the cards in this folder: from here on the session is kept (see Replay).
    void starting(const std::string &cards);
    // The next game is one that was kept. Its cards go to `scratch`.
    bool watch(const std::string &file, int fight, const std::string &scratch);

    // `cards` is the folder with mc0 and mc1; the host's are copied for everybody to `scratch`.
    bool host(uint16_t port, const std::string &cards, const std::string &scratch);
    bool join(const std::string &address, const std::string &scratch); // "1.2.3.4" or "1.2.3.4:port"
    Stage poll();                                                     // call often while setting up
    std::vector<Member> members();                                    // the host first, then as they came
    bool canStart();
    void start(); // the host's
    void cancel();
    std::string error();
    float progress(); // of what this side has to receive
    // The addresses others may reach this machine at.
    std::vector<std::string> localAddresses();
    // What all copies must share; shown to the player.
    const char *version();

    // ---- Playing ----
    // Whether the game must not depend on this machine: a session with somebody, or a scripted test run.
    bool active();
    bool online();
    // Runs as fast as it can (tests).
    bool unpaced();
    // The blank `tick` begins: settles the pads for it, waiting for the others when needed. `ram` is compared between
    // all a piece at a time. `sample` reads a player of this machine; -1 for whoever is at it.
    void verticalBlank(uint64_t tick, uint8_t *ram, size_t ramSize, const std::function<Pad(int port)> &sample, const std::atomic<bool> &stop);
    void blank(uint64_t tick, uint8_t *ram, size_t ramSize, const std::function<Pad(int port)> &sample, const std::atomic<bool> &stop);
    const Pad &pad(int port);
    // Extra time to hold the next blank, so that a side that runs ahead lets the others catch up. Less than nothing for
    // one that watches and has fallen behind.
    std::chrono::nanoseconds hold();
    // The date, the same everywhere. Broken down without a time zone.
    std::time_t clock();
    void clock(std::tm &out);
    void finish();

    // ---- For the window's thread ----
    struct Status
    {
        bool online = false, lost = false, diverged = false;
        int waitingFor = -1; // who the game stands still for
        int ping = 0, delay = 0;
        int me = 0;
        std::array<int, 2> seats{-1, -1};
        std::vector<int> line;                // who comes next
        std::array<int, kRoom> wins{};        // fights
        int streak = 0;                       // fights in a row of the last winner
        bool fighting = false;                // the bars are on screen
        int decided = 0;                      // how many fights ended; a new one when it changes
        int winner = -1, loser = -1;          // of the last; -1 for a draw
        std::array<bool, kRoom> gone{};
        int left = 0, lastLeft = -1;          // how many went, and who last
    };
    Status status();
    // By the numbers status() uses. Does not change while playing.
    const std::vector<Player> &people();
}
