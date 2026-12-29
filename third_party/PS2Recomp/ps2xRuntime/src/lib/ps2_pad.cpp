#include "runtime/ps2_pad.h"
#include "Controls.h"
#include "ps2_host_backend.h"
#include <cmath>
#include <cstring>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
    // In the order of Controls::Action.
    constexpr uint16_t kMasks[Controls::kActions] = {PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_CROSS, PAD_CIRCLE, PAD_SQUARE, PAD_TRIANGLE,
                                                    PAD_L1, PAD_R1, PAD_L2, PAD_R2, PAD_START, PAD_SELECT};
}

// Which gamepad a player holds. Windows may give one another number when it comes back after sleeping or being unplugged,
// or put something that is not a gamepad first: a player without theirs gets the next one nobody has.
static int gamepadOf(int port)
{
    constexpr int kGamepads = 4;
    static int held[2] = {-1, -1};
    if (held[port] >= 0 && IsGamepadAvailable(held[port]))
        return held[port];
    held[port] = -1;
    // The second player's is never the only one: the first player goes first.
    if (port == 1 && (held[0] < 0 || !IsGamepadAvailable(held[0])) && gamepadOf(0) < 0)
        return -1;
    for (int i = 0; i < kGamepads; ++i)
        if (IsGamepadAvailable(i) && held[1 - port] != i)
        {
            held[port] = i;
            break;
        }
    return held[port];
}

// `gamepad`: -1 for the one the player holds.
static bool readMachine(int port, int slot, uint8_t *data, size_t size, int gamepad = -1)
{
    if (!data || size < 32)
        return false;
    if (port < 0 || port > 1 || slot != 0)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    static const Controls::Set controls = Controls::fromEnvironment();
    uint16_t btns = 0xFFFFu;
    // Player 1: keyboard and first gamepad. Player 2: numeric pad and second gamepad.
    const int kGamepad = gamepad >= 0 ? gamepad : gamepadOf(port);
    const bool useGamepad = kGamepad >= 0 && IsGamepadAvailable(kGamepad);
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    if (useGamepad)
    {
        for (int action = 0; action < Controls::kActions; ++action)
            if (IsGamepadButtonDown(kGamepad, controls.buttons[static_cast<size_t>(port)][static_cast<size_t>(action)]))
                clearBit(kMasks[action]);

        // A small dead zone keeps a worn stick from drifting.
        auto stick = [&](int axis) -> uint8_t
        {
            const float value = GetGamepadAxisMovement(kGamepad, axis);
            if (value > -0.12f && value < 0.12f)
                return kPadStickCenter;
            const float scaled = 128.0f + value * 127.0f;
            return static_cast<uint8_t>(scaled < 0.0f ? 0.0f : (scaled > 255.0f ? 255.0f : scaled));
        };
        data[4] = stick(GAMEPAD_AXIS_RIGHT_X);
        data[5] = stick(GAMEPAD_AXIS_RIGHT_Y);
        data[6] = stick(GAMEPAD_AXIS_LEFT_X);
        data[7] = stick(GAMEPAD_AXIS_LEFT_Y);
    }

    for (int action = 0; action < Controls::kActions; ++action)
        if (IsKeyDown(controls.keys[static_cast<size_t>(port)][static_cast<size_t>(action)]))
            clearBit(kMasks[action]);
    if (port == 0)
        for (const Controls::Extra &extra : Controls::kExtra)
            if (IsKeyDown(extra.key) && !controls.usesKey(extra.key))
                clearBit(kMasks[extra.action]);

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}

NetSession::Pad PSPadBackend::local(int port)
{
    uint8_t data[32]{};
    NetSession::Pad pad{0xFF, 0xFF, 0x80, 0x80, 0x80, 0x80};
    if (port >= 0)
    {
        if (readMachine(port, 0, data, sizeof(data)))
            std::memcpy(pad.data(), data + 2, pad.size());
        return pad;
    }
    // Only one person plays at each machine of a room: whatever they hold counts.
    for (int gamepad = 0; gamepad < 4; ++gamepad)
    {
        if (gamepad > 0 && !IsGamepadAvailable(gamepad))
            continue;
        if (!readMachine(0, 0, data, sizeof(data), gamepad))
            continue;
        pad[0] &= data[2];
        pad[1] &= data[3];
        for (size_t i = 2; i < pad.size(); ++i)
            if (std::abs(static_cast<int>(data[i + 2u]) - kPadStickCenter) > std::abs(static_cast<int>(pad[i]) - kPadStickCenter))
                pad[i] = data[i + 2u];
    }
    return pad;
}

bool PSPadBackend::readState(int port, int slot, uint8_t *data, size_t size)
{
    if (!NetSession::active())
        return readMachine(port, slot, data, size);
    if (!data || size < 32 || port < 0 || port > 1 || slot != 0)
        return false;
    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    const NetSession::Pad &pad = NetSession::pad(port);
    std::memcpy(data + 2, pad.data(), pad.size());
    return true;
}
