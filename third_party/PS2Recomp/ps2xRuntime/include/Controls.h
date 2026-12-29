#pragma once

#include <array>
#include <cstdlib>
#include <string>

// What each player presses for each button of the PS2's pad: a key of the keyboard and a button of a gamepad, by
// raylib's numbers. Kept in the settings file as a list of numbers in the order of Action.
namespace Controls
{
    enum Action
    {
        kUp,
        kDown,
        kLeft,
        kRight,
        kCross,
        kCircle,
        kSquare,
        kTriangle,
        kL1,
        kR1,
        kL2,
        kR2,
        kStart,
        kSelect,
        kActions
    };
    using List = std::array<int, kActions>;

    // raylib's KEY_* and GAMEPAD_BUTTON_*, which not everything that includes this knows.
    constexpr std::array<List, 2> kKeys{{
        {265, 264, 263, 262, 88, 67, 90, 86, 81, 69, 340, 344, 257, 258},
        {73, 75, 74, 76, 322, 326, 324, 328, 327, 329, 321, 323, 335, 330},
    }};
    constexpr List kButtons{1, 3, 4, 2, 7, 6, 8, 5, 9, 11, 10, 12, 15, 13};
    // The first player's other keys, as long as nothing else uses them.
    struct Extra
    {
        int key;
        Action action;
    };
    constexpr Extra kExtra[] = {{87, kUp}, {83, kDown}, {65, kLeft}, {68, kRight}, {32, kCross}};

    struct Set
    {
        std::array<List, 2> keys = kKeys;
        std::array<List, 2> buttons{kButtons, kButtons};

        bool usesKey(int key) const
        {
            for (const List &list : keys)
                for (const int k : list)
                    if (k == key)
                        return true;
            return false;
        }
    };

    inline std::string text(const List &list)
    {
        std::string out;
        for (const int v : list)
            out += (out.empty() ? "" : ",") + std::to_string(v);
        return out;
    }
    // Leaves the list as it was unless all of it is there.
    inline void read(const char *from, List &list)
    {
        List out{};
        for (int &v : out)
        {
            char *end = nullptr;
            const long value = from ? std::strtol(from, &end, 10) : 0;
            if (!from || end == from || value <= 0 || value > 400)
                return;
            v = static_cast<int>(value);
            from = *end == ',' ? end + 1 : end;
        }
        list = out;
    }
    inline Set fromEnvironment()
    {
        Set out;
        read(std::getenv("PS2X_KEYS1"), out.keys[0]);
        read(std::getenv("PS2X_KEYS2"), out.keys[1]);
        read(std::getenv("PS2X_BUTTONS1"), out.buttons[0]);
        read(std::getenv("PS2X_BUTTONS2"), out.buttons[1]);
        return out;
    }
}
