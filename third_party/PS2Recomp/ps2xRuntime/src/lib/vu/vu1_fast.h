#pragma once

#include "runtime/ps2_vu1.h"

#include <cstdint>
#include <memory>

class PS2Memory;

// Vectorised VU1 engine. It keeps the interlock and flag/Q/P latency rules of VU1Interpreter, but resolves
// them when a result is read instead of replaying every pipeline each cycle.
class Vu1FastEngine
{
public:
    Vu1FastEngine();
    ~Vu1FastEngine();

    // Runs a program to its E bit. `resume` continues from the current PC (VIF MSCNT).
    // Returns false when the program needs the reference interpreter (nothing has been executed then).
    bool run(VU1Interpreter &reference, PS2Memory &memory, GS &gs, uint32_t startPc, uint32_t top, uint32_t itop, bool resume);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
