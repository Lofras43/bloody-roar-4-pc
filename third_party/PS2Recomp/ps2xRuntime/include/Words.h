#pragma once

#include <string>

// What the player reads. Written in Spanish all over the program and looked up here for English; what is not found stays
// as it is.
namespace Words
{
    bool english();
    void setEnglish(bool on);
    bool systemSpeaksSpanish();
    std::string tr(const std::string &spanish);
}
