#pragma once

// [netplay] Two-player online play by input lockstep (PS2X_DETERMINISTIC=1 makes both games the same function of
// their inputs; see NetPlay.cpp).

#include <cstdint>

class PS2Runtime;

namespace ps2_net
{
    // One pad's input for one frame: what crosses the network.
    struct PadSample
    {
        uint16_t buttons = 0xFFFFu; // active-low, as the pad reports it
        uint8_t lx = 0x80u, ly = 0x80u, rx = 0x80u, ry = 0x80u;
    };

    // PS2X_NET_PLAYER=1|2 and a transport (PS2X_NET_RELAY + PS2X_NET_TOKEN, PS2X_NET=<host:port> or
    // PS2X_NET_LISTEN=<port>). Read once.
    bool enabled();

    // The local player's pad right now (host controller, keyboard, GS host window, PS2X_PAD_SCRIPT). In Pad.cpp.
    PadSample sampleLocalPad(PS2Runtime *runtime);

    // At every VBlankStart, on the EE executor thread: sends this frame's local input and waits for the other
    // player's. Blocks the game while the other one is behind.
    void onVsync(uint64_t vsync, const uint8_t *rdram, PS2Runtime *runtime);

    // The input a pad port reads this frame while netplay runs (port 0 = player 1, port 1 = player 2).
    bool padFor(int port, PadSample &out);
}
