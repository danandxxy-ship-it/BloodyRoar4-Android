#include "iop_sysmem.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <cstdio>
#include <string>

namespace ps2x::iop::detail
{
    IopSysmem::IopSysmem(IopHost &host, IopMemory &memory) noexcept
        : m_host(host), m_memory(memory)
    {
    }

    bool IopSysmem::dispatchImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const uint32_t a2 = cpu.gpr[6];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 4: // AllocSysMemory
        {
            const uint32_t address = a0 == 2u
                                         ? m_memory.allocate(a1, 16u, a2)
                                         : m_memory.allocate(a1, 16u);
            if (address == 0u)
            {
                // Which blocks hold the heap (16 KB and up), to tell leaks from a small heap.
                std::string blocks;
                char item[32];
                for (const IopMemory::Allocation &block : m_memory.allocations())
                {
                    if (block.size < 0x4000u)
                        continue;
                    std::snprintf(item, sizeof(item), " %x+%x", block.address, block.size);
                    blocks += item;
                }
                m_host.log(LogLevel::Warning, "[IOP] AllocSysMemory failed: type=" + std::to_string(a0) +
                                                  " size=" + std::to_string(a1) +
                                                  " maxFree=" + std::to_string(m_memory.maxFreeMemory()) +
                                                  " blocks:" + blocks);
            }
            setV0(address);
            return true;
        }
        case 5: // FreeSysMemory
            setV0(m_memory.freeAllocation(a0) ? 0u : 0xFFFFFFFFu);
            return true;
        case 6: // QueryMemSize
            setV0(IopMemory::RamSize);
            return true;
        case 7: // QueryMaxFreeMemSize
        case 8: // QueryTotalFreeMemSize
            setV0(m_memory.maxFreeMemory());
            return true;
        case 9: // QueryBlockTopAddress
            if (const auto block = m_memory.allocationContaining(a0))
                setV0(block->address);
            else
                setV0(0u);
            return true;
        case 10: // QueryBlockSize
            if (const auto block = m_memory.allocationContaining(a0))
                setV0(block->size);
            else
                setV0(0xFFFFFFFFu);
            return true;
        case 14: // Kprintf
        {
            const std::string format = m_memory.readString(a0, 512u);
            std::string line = std::string("[IOP Kprintf] ") + format;
            // Show the first argument when it is a string (abort/assert messages use "%s").
            const size_t firstConversion = format.find('%');
            if (firstConversion != std::string::npos && firstConversion + 1u < format.size() &&
                format[firstConversion + 1u] == 's' && a1 != 0u)
            {
                line += " | arg: " + m_memory.readString(a1, 512u);
            }
            m_host.log(LogLevel::Info, line);
            setV0(static_cast<uint32_t>(format.size()));
            return true;
        }
        case 15:
            setV0(0u);
            return true;
        default:
            return false;
        }
    }
}
