#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <vector>

// Ahead-of-time compiler for VU1 microprograms: finds the microcode embedded in a PS2 executable (VIF MPG chains) and
// writes C++ that does the same work as Vu1FastEngine's interpreter. The same as tools/vu1_aot.py, letter by letter,
// for machines without Python; that one explains how it works.
namespace Vu1Compiler
{
    // The contents of vu1_aot_00.cpp and so on, and last that of vu1_aot_table.cpp. Without their first lines (`head`).
    // Throws std::runtime_error. `entries` are instruction indices that programs are started at besides their first.
    std::vector<std::string> compile(const std::vector<uint8_t> &elf, const std::set<int> &entries, int files);
    extern const char *const head;
}
