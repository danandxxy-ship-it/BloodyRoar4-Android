#include "iop_stdio.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace ps2x::iop::detail
{
    IopStdio::IopStdio(IopHost &host, IopMemory &memory) noexcept
        : m_host(host), m_memory(memory)
    {
    }

    bool IopStdio::dispatchImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        const auto logString = [&](std::string_view prefix, uint32_t address, uint32_t resultBias = 0u)
        {
            const std::string text = m_memory.readString(address, 2048u);
            m_host.log(LogLevel::Info, std::string(prefix) + text);
            setV0(static_cast<uint32_t>(text.size()) + resultBias);
        };
        // printf-style formatting with the MIPS o32 argument list (a0..a3, then the stack).
        const auto formatArgs = [&](uint32_t formatAddress, unsigned firstArg)
        {
            const std::string format = m_memory.readString(formatAddress, 2048u);
            unsigned argIndex = firstArg;
            const auto nextArg = [&]() -> uint32_t
            {
                const unsigned index = argIndex++;
                if (index < 4u)
                    return cpu.gpr[4 + index];
                return m_memory.read32(cpu.gpr[29] + 16u + (index - 4u) * 4u);
            };
            std::string out;
            for (size_t i = 0; i < format.size(); ++i)
            {
                if (format[i] != '%')
                {
                    out += format[i];
                    continue;
                }
                std::string spec = "%";
                size_t j = i + 1;
                while (j < format.size() && std::strchr("-+ #0123456789.", format[j]))
                    spec += format[j++];
                while (j < format.size() && (format[j] == 'l' || format[j] == 'h'))
                    ++j;
                if (j >= format.size())
                    break;
                const char conversion = format[j];
                char buffer[512];
                buffer[0] = '\0';
                switch (conversion)
                {
                case '%':
                    std::snprintf(buffer, sizeof(buffer), "%%");
                    break;
                case 's':
                {
                    const uint32_t address = nextArg();
                    const std::string text = address ? m_memory.readString(address, 400u) : std::string("(null)");
                    std::snprintf(buffer, sizeof(buffer), (spec + "s").c_str(), text.c_str());
                    break;
                }
                case 'c':
                    std::snprintf(buffer, sizeof(buffer), (spec + "c").c_str(), static_cast<int>(nextArg() & 0xFFu));
                    break;
                case 'd':
                case 'i':
                    std::snprintf(buffer, sizeof(buffer), (spec + "d").c_str(), static_cast<int32_t>(nextArg()));
                    break;
                case 'u':
                case 'x':
                case 'X':
                case 'o':
                    std::snprintf(buffer, sizeof(buffer), (spec + conversion).c_str(), nextArg());
                    break;
                case 'p':
                    std::snprintf(buffer, sizeof(buffer), "0x%x", nextArg());
                    break;
                default:
                    std::snprintf(buffer, sizeof(buffer), "%s%c", spec.c_str(), conversion);
                    break;
                }
                out += buffer;
                i = j;
            }
            return out;
        };

        switch (ordinal)
        {
        case 4: // printf
        {
            std::string text = formatArgs(a0, 1u);
            const uint32_t length = static_cast<uint32_t>(text.size());
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                text.pop_back();
            m_host.log(LogLevel::Info, "[IOP printf] " + text);
            setV0(length);
            return true;
        }
        case 5: // getchar
        case 10:
            setV0(0xFFFFFFFFu);
            return true;
        case 6: // putchar
            m_host.log(LogLevel::Info, std::string("[IOP putchar] ") + static_cast<char>(a0 & 0xFFu));
            setV0(a0 & 0xFFu);
            return true;
        case 7: // puts
            logString("[IOP puts] ", a0, 1u);
            return true;
        case 8: // gets
        case 13:
            setV0(0u);
            return true;
        case 9: // fdprintf
            logString("[IOP fdprintf] ", a1);
            return true;
        case 11:
            setV0(a0 & 0xFFu);
            return true;
        case 12: // fdputs
            logString("[IOP fdputs] ", a0);
            return true;
        case 14: // vfdprintf
            logString("[IOP vfdprintf] ", a1);
            return true;
        default:
            return false;
        }
    }
}
