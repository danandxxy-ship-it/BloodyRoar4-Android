#pragma once

#include "runtime/ps2_byte_span.h"

#include <cstddef>
#include <cstdint>

struct GSRegisters;

// Records everything the game sends to the GS as a PCSX2 GS dump (.gs, uncompressed): GIF
// transfers per path, privileged register snapshots and vsyncs. The PCSX2 GS (hardware
// renderers: Vulkan/D3D12/D3D11/OpenGL, upscaling) replays it, which lets that renderer draw
// the recompiled game. Enabled with PS2X_GS_DUMP=<file>; PS2X_GS_DUMP_FRAMES=<n> stops after n
// vsyncs and PS2X_GS_DUMP_MAX_MB caps the size (default 8192).
// PS2X_GS_LIVE=1 instead streams the same data, live, to the PCSX2 GS host window
// ("pcsx2-gsrunner -live", started automatically; PS2X_GSHOST / PS2X_GSHOST_ARGS override
// its path and arguments, default "-renderer vulkan -ini nba_street.ini": 4K, see gshost\nba_street.ini;
// add "-fullscreen" to start in fullscreen; PS2X_GSHOST_CONSOLE=1 keeps the host's console window).
// PS2X_LIVE_SERIAL sets the serial in the dump header and for the host (default SLUS-21126); the
// host itself reads PS2X_LIVE_TITLE (window title) and PS2X_HOST_WINDOW (WxH client size).
namespace ps2_gsdump
{
    bool active();
    bool liveActive();
    // Pad state of the live GS host window (it has the keyboard focus): active-high libpad
    // buttons and lx|ly<<8|rx<<16|ry<<24. False when not running live.
    bool remotePad(uint32_t &buttons, uint32_t &axes);
    // The GS host's options menu is open (it owns keyboard and gamepad): give the game no input.
    bool hostMenuOpen();
    // [netplay] The online banner the GS host draws over the game (RingHeader::netStatus: 2 waiting for the other player,
    // 3 connected, 4 could not connect, 6 the connection was lost; 0 none).
    void setNetStatus(uint32_t status);
    // The physical controller belongs to this instance: its GS host window (or no host) is in front.
    // Two instances on one PC must not both follow the same gamepad.
    bool inputFocused();
    // 60 fps switch of the live host's options menu (ring version 2). liveFps60Requested returns the
    // host's latest request (true = 60 fps) and consumes it, or current when there is none;
    // publishLiveFps60 reports the game's mode back so the menu shows it. No-ops when not live.
    bool liveFps60Requested(bool current);
    void publishLiveFps60(bool on);
    // path: 1, 2 or 3 (GIF PATH1 = VU1 XGKICK, PATH2 = VIF1 DIRECT, PATH3 = GIF DMA).
    void transfer(int path, const uint8_t *data, uint32_t sizeBytes);
    // A register written outside a GIF packet (HLE'd library code): recorded as an A+D packet.
    void writeRegister(uint8_t reg, uint64_t value);
    // GS -> EE (local -> host) transfer of qwc quadwords.
    void readFifo(uint32_t qwc);
    // readFifo for bytes / 16 quadwords, then (live) waits for the GS host's answer and copies it
    // into dst. True when dst was filled entirely; false (dst untouched) without a live host, on timeout
    // (PS2X_GSLIVE_READBACK_MS, default 3000) or with PS2X_GSLIVE_READBACK=0.
    bool readFifoInto(uint8_t *dst, uint32_t bytes);
    // Live only: the GS host also runs VIF1 + VU1 (PCSX2's microVU recompiler). The game's
    // VIF1 stream is forwarded with vif1() and local VU1 execution / PATH1 / PATH2 output are
    // skipped. Default on in live mode; PS2X_REMOTE_VU=0 keeps VU1 local.
    bool remoteVu();
    void vif1(const uint8_t *data, uint32_t sizeBytes);
    // The same packet from pieces (a DMA chain read in place): one VIF1 packet of their bytes in
    // order, without gathering them first.
    void vif1(const Span *spans, size_t count);
    // A game write to a VIF1 register the host's VIF1 must see (FBRST, ERR, MARK).
    void vif1Register(uint32_t address, uint32_t value);
    void vsync(const GSRegisters &regs, int field);
}
