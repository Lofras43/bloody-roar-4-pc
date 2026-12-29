#pragma once

#include <string>

// The menu that opens when the program starts without a game to boot: plays, sets up video, shows the controls and
// installs the game from the player's own disc image. Leaves the window open for the game and its choices in the
// PS2X_* environment. Returns the file to boot, or nothing when the player leaves.
std::string RunLauncher();

// A box with a message (in Spanish; it is shown in the player's language), when there is no window to say it in.
void ShowTrouble(const char *text);
