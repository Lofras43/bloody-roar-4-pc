#include "MatchWatch.h"

#include <cstdlib>
#include <cstring>

namespace
{
    // SLUS-20795. Three pointers next to each other: the fight and both fighters.
    constexpr uint32_t kFight = 0x3FFE24u, kFighter[2] = {0x3FFE28u, 0x3FFE2Cu};
    constexpr uint32_t kPhase = 0x08u, kNeeded = 0x1Cu; // of the fight; rounds that decide it
    constexpr uint32_t kSide = 0x04u, kMachine = 0x10u, kPort = 0x14u, kLost = 0x24u;

    uint32_t word(const uint8_t *ram, size_t size, uint32_t at)
    {
        uint32_t value = 0;
        if (at + 4u <= size)
            std::memcpy(&value, ram + at, 4);
        return value;
    }
}

MatchWatch::Result MatchWatch::look(const uint8_t *ram, size_t size)
{
    const uint32_t fight = word(ram, size, kFight) & 0x1FFFFFFu;
    uint32_t fighter[2], lost[2];
    bool people = fight != 0u;
    for (int i = 0; i < 2; ++i)
    {
        fighter[i] = word(ram, size, kFighter[i]) & 0x1FFFFFFu;
        people = people && fighter[i] != 0u && (m_anybody || word(ram, size, fighter[i] + kMachine) == 0u) && word(ram, size, fighter[i] + kSide) == static_cast<uint32_t>(i) &&
                 (m_anybody || word(ram, size, fighter[i] + kPort) == static_cast<uint32_t>(i));
        m_machine[i] = word(ram, size, fighter[i] + kMachine) != 0u;
        lost[i] = people ? word(ram, size, fighter[i] + kLost) : 0u;
    }
    const uint32_t needed = word(ram, size, fight + kNeeded), phase = word(ram, size, fight + kPhase);
    // Memory is reused between fights: only what makes sense together counts.
    m_fighting = people && needed >= 1u && needed <= 9u && lost[0] <= needed && lost[1] <= needed && phase <= 32u;
    if (!m_fighting)
        return kNone;
    m_lost[0] = static_cast<int>(lost[0]), m_lost[1] = static_cast<int>(lost[1]);
    if (lost[0] < needed && lost[1] < needed)
    {
        m_armed = m_armed || (lost[0] == 0u && lost[1] == 0u);
        return kNone;
    }
    if (!m_armed)
        return kNone;
    m_armed = false;
    return lost[0] == lost[1] ? kDraw : lost[0] > lost[1] ? kSecond : kFirst;
}

void UnlockFighters(uint8_t *ram, size_t size)
{
    // One word for each, not zero once earned: Kohryu, Uranus, Shina, Long and the dragon, who has to be earned. Again at every blank: loading a card sets them.
    constexpr uint32_t kEarned = 0x3FFE58u, kCount = 5u, kYes = 1u;
    static const uint32_t given = std::getenv("PS2X_UNLOCK") ? static_cast<uint32_t>(std::strtoul(std::getenv("PS2X_UNLOCK"), nullptr, 0)) : 15u;
    for (uint32_t i = 0; i < kCount; ++i)
        if (((given >> i) & 1u) != 0u && word(ram, size, kEarned + i * 4u) == 0u && kEarned + i * 4u + 4u <= size)
            std::memcpy(ram + kEarned + i * 4u, &kYes, 4);
}
