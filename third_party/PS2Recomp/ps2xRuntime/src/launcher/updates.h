#pragma once

#include <string>

// Whether a newer version was published. Asks GitHub once, in the background, for the latest release of the project
// this was built for (the PS2X_REPOSITORY option); without one, or without a connection, there is just never news.
namespace Updates
{
    void look();
    std::string newer(); // its number, or nothing
    std::string page();
}
