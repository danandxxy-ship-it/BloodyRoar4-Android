#pragma once

#include <cstdint>

namespace ps2_gsdump
{
    // A piece of a stream (e.g. one part of a DMA chain, read in place).
    struct Span
    {
        const uint8_t *data;
        uint32_t size;
    };
}
