#pragma once

#include <filesystem>

// The game's part of the program when it is not inside the executable (the PS2X_GAME_MODULE option): a library that
// ps2xPrepare makes on each machine from the player's own copy. With the game inside, there is nothing to load.
namespace GameModule
{
    bool separate();
    // Where that of this version goes, for a game installed in `game`.
    std::filesystem::path file(const std::filesystem::path &game);
    // Before the runtime starts. False: it is missing, or belongs to another version.
    bool load(const std::filesystem::path &game);
}
