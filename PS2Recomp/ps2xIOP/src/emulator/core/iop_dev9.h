#pragma once

#include <cstdint>
#include <optional>

namespace ps2x::iop::detail
{
    // DEV9 expansion bay with the SMAP network adapter. The register model and the user-mode
    // network stack (sockets NAT + internal DHCP/DNS) are PCSX2's DEV9 code (src/emulator/dev9);
    // this class routes IOP accesses to it and turns its interrupts into IOP events.
    //
    // Disabled unless PS2X_NET=1 (then the disc's DEV9.IRX detects a CXD9611 expansion bay).
    // PS2X_NET_HOSTS="name=a.b.c.d;..." adds DNS overrides, PS2X_NET_SERVER=a.b.c.d maps the
    // game's EA Online hosts to that address, PS2X_NET_LOG=0/1/2 sets the log level.
    class Dev9
    {
    public:
        static constexpr int kIrqLine = 13;      // INTC line of the SPEED chip
        static constexpr int kDmaIrq = 0x29;     // intrman number of DMA channel 8 completion
        static constexpr uint32_t kDmaMadr = 0x1F801510u;
        static constexpr uint32_t kDmaBcr = 0x1F801514u;
        static constexpr uint32_t kDmaChcr = 0x1F801518u;

        [[nodiscard]] static bool enabled();
        [[nodiscard]] static bool contains(uint32_t phys);

        void reset();

        [[nodiscard]] uint8_t read8(uint32_t phys);
        [[nodiscard]] uint16_t read16(uint32_t phys);
        [[nodiscard]] uint32_t read32(uint32_t phys);
        void write8(uint32_t phys, uint8_t value);
        void write16(uint32_t phys, uint16_t value);
        void write32(uint32_t phys, uint32_t value);

        // DMA channel 8. Returns true when the transfer completed (DMA interrupt due).
        bool dma(uint8_t *memory, uint32_t bytes, bool toDevice);

        // Polled from the IOP scheduler: moves received frames into the SMAP interrupt cause and
        // returns the delay (IOP cycles) of a pending DEV9 interrupt, if one was raised.
        [[nodiscard]] std::optional<uint64_t> poll();
        // Level of the SPEED interrupt output (cause & mask), used to re-raise an interrupt the
        // driver left pending.
        [[nodiscard]] bool irqLevel() const;

    private:
        void ensureOpen();
    };
}
