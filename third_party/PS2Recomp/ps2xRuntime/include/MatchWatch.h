#pragma once

#include <cstddef>
#include <cstdint>

// What the fight looks like from outside, read from the game's own memory. A function of that memory alone, so all
// the machines of an online game see the same at the same blank.
class MatchWatch
{
public:
    // `anybody`: fights against the machine count too.
    explicit MatchWatch(bool anybody = false) : m_anybody(anybody) {}
    enum Result
    {
        kNone = -1,
        kFirst,  // the left one won
        kSecond,
        kDraw,
    };
    // Once per vertical blank. Something other than kNone only at the blank a fight between two people is decided.
    Result look(const uint8_t *ram, size_t size);

    bool fighting() const { return m_fighting; } // two people, their bars on screen
    int lost(int side) const { return m_lost[side & 1]; }
    bool fresh() const { return m_armed; } // nobody has lost the fight yet
    bool machine(int side) const { return m_machine[side & 1]; }

private:
    bool m_anybody = false, m_fighting = false, m_armed = false;
    bool m_machine[2] = {false, false};
    int m_lost[2] = {0, 0};
};

// Shina, Long, Uranus and Kohryu can be chosen without earning them in Career. The dragon still has to be.
void UnlockFighters(uint8_t *ram, size_t size);
