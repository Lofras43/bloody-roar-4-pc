#ifndef PS2_PAD_H
#define PS2_PAD_H

#include "NetSession.h"
#include <cstddef>
#include <cstdint>

class PSPadBackend
{
public:
    PSPadBackend() = default;
    ~PSPadBackend() = default;

    bool readState(int port, int slot, uint8_t *data, size_t size);
    // What that player is pressing; -1 for the only one at this machine, with any gamepad and the first player's keys.
    static NetSession::Pad local(int port);
};

#endif
