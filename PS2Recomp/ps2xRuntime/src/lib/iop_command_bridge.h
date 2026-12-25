#pragma once

#include <cstddef>
#include <cstdint>

namespace ps2x::iop
{
    class IopSubsystem;
}

// Lets EE-side HLE stubs (sceSifSendCmd) reach the IOP subsystem owned by PS2Runtime without
// widening PS2Runtime's public interface.
namespace ps2_iop_bridge
{
    void setActiveSubsystem(ps2x::iop::IopSubsystem *subsystem);
    bool deliverEeCommand(uint32_t commandId, const void *packet, size_t packetSize);
}
