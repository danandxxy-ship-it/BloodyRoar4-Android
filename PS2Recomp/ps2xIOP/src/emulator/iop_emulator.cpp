#include "iop_emulator.h"
#include "imports/iop_cdvd.h"
#include "core/iop_cpu.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "services/iop_module_loader.h"
#include "services/iop_rpc.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"
#include "iop_hle_routines.h"
#include "ps2x/host_intrin.h"

// IOP time breakdown (rdtsc ticks), read by the game override's PS2X_NBA_FRAME_LOG report.
uint64_t g_iopStatCpuTicks = 0;    // guest threads (interpreter, includes imports)
uint64_t g_iopStatImportTicks = 0; // native import handlers (libsd, sysclib, ...)
uint64_t g_iopStatSpu2Ticks = 0;   // SPU2 emulation
uint64_t g_iopStatRunTicks = 0;    // whole runCycles() slices
uint64_t g_iopStatRunCalls = 0;    // runCycles() calls
uint64_t g_iopStatEeCalls = 0;     // runEeCycles() calls (one per EE checkpoint)

#include <algorithm>
#include <array>
#include <chrono>
#include <unordered_map>
#include <vector>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <utility>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }

        bool iequals(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

    }

    class IopEmulator::Impl final : public IopGuestExecutor
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            std::string moduleName; // from .iopmod
            uint16_t version = 0;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(host, memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            reset();
        }

        void reset()
        {
            memory.reset();
            kernel.reset();
            modules.clear();
            imports.reset();
            rpc.reset();
            eeCommandScratch = 0u; // memory.reset() released it
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            pendingGuestCallbacks.clear();
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            totalCycles = 0;
            lastSpu2Service = 0;
            iopTargetCycles = 0;
            totalInstructions = 0;
            eeCycleCarry = 0;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            dev9IrqDue.reset();
            dev9LastDispatch = 0u;
            servicingDev9 = false;
            alarms.clear();
            servicingAlarms = false;
            callDepth = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            memory.write8(address, value);
            schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            memory.write16(address, value);
            schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            memory.write32(address, value);
            schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (const auto dma = memory.takeDmaStart())
            {
                pendingDmaInterrupts[dma->irq] = totalCycles + dma->delayCycles;
                static uint32_t s_dmaLogs = 0;
                if (s_dmaLogs < 16u)
                {
                    ++s_dmaLogs;
                    std::ostringstream out;
                    out << "[IOP] SPU2 DMA start irq=0x" << std::hex << dma->irq << std::dec
                        << " delay=" << dma->delayCycles;
                    log(LogLevel::Info, out.str());
                }
            }
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            Missing,
        };

        // Libraries dispatchImport handles natively (it reaches imports.resolve only for the rest,
        // and for their ordinals it doesn't implement)
        static bool isHleLibrary(const std::string &library)
        {
            static constexpr std::string_view kHle[] = {
                "cdvdman", "dmacman", "heaplib", "intrman", "ioman", "loadcore", "modload",
                "secrman", "sifcmd", "sifman", "stdio", "sysclib", "sysmem", "thbase",
                "thevent", "thmsgbx", "threadman", "thsemap", "thvpool", "timrman", "vblank"};
            for (const std::string_view name : kHle)
                if (iequals(library, name))
                    return true;
            return false;
        }

        ImportDisposition dispatchImport(const IopImportCall &call, CpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "cdvdman") && cdvd.dispatchImport(call.ordinal, cpu))
            {
                if (const auto callback = cdvd.takeCompletionCallback())
                {
                    pendingGuestCallbacks.emplace(
                        totalCycles + kCdvdCompletionCycles,
                        ScheduledGuestCallback{
                            callback->address,
                            callback->gp,
                            callback->reason,
                        });
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "loadcore") && loadcore.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if ((iequals(call.library, "thbase") || iequals(call.library, "threadman")) && dispatchAlarmImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "thbase") || iequals(call.library, "threadman"))
            {
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thsemap"))
            {
                return kernel.dispatchSemaphoreImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thevent"))
            {
                return kernel.dispatchEventImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thmsgbx"))
            {
                return kernel.dispatchMessageBoxImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thvpool"))
            {
                return kernel.dispatchVplImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "sifcmd"))
            {
                return rpc.dispatchSifCmdImport(call.ordinal, cpu, *this)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "intrman") && intrman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "secrman"))
            {
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                default:
                    break;
                }
            }
            if (iequals(call.library, "modload") && dispatchModloadQuery(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "modload") && call.ordinal == 13u)
            {
                checkKelfPathCallback = {a0, cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "ioman") && ioman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sifman"))
            {
                return rpc.dispatchSifManImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman"))
            {
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "stdio") && stdio.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sysclib"))
            {
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "heaplib") && heaplib.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            // At most 5 warnings per import (EA VoIP polls the absent USB headset library forever).
            static std::map<std::string, uint32_t> s_missingCounts;
            if (++s_missingCounts[call.library + ":" + std::to_string(call.ordinal)] <= 5u)
            {
                std::ostringstream out;
                out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                    << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc;
                log(LogLevel::Warning, out.str());
            }
            setV0(0);
            return ImportDisposition::Missing;
        }

        // THBASE alarms: SetAlarm/iSetAlarm(iop_sys_clock_t *, handler, arg), CancelAlarm/
        // iCancelAlarm(handler, arg). The handler runs in interrupt context when the time is up and
        // returns the next interval in system clock ticks (0 = stop). SMAP polls the PHY link with
        // one; without it INET never sees the link and never starts DHCP.
        bool dispatchAlarmImport(uint16_t ordinal, CpuState &cpu)
        {
            constexpr uint32_t kErrorNotFound = static_cast<uint32_t>(-418); // KE_NOTFOUND_HANDLER
            switch (ordinal)
            {
            case 35: // SetAlarm
            case 36: // iSetAlarm
            {
                const uint64_t ticks = static_cast<uint64_t>(memory.read32(cpu.gpr[4])) |
                                       (static_cast<uint64_t>(memory.read32(cpu.gpr[4] + 4u)) << 32u);
                Alarm alarm{cpu.gpr[5], cpu.gpr[6], cpu.gpr[28]};
                for (auto it = alarms.begin(); it != alarms.end(); ++it)
                    if (it->second.handler == alarm.handler && it->second.argument == alarm.argument)
                    {
                        cpu.gpr[2] = static_cast<uint32_t>(-419); // KE_FOUND_HANDLER
                        return true;
                    }
                alarms.emplace(totalCycles + std::max<uint64_t>(ticks, 1u), alarm);
                cpu.gpr[2] = 0u;
                return true;
            }
            case 37: // CancelAlarm
            case 38: // iCancelAlarm
                for (auto it = alarms.begin(); it != alarms.end(); ++it)
                    if (it->second.handler == cpu.gpr[4] && it->second.argument == cpu.gpr[5])
                    {
                        alarms.erase(it);
                        cpu.gpr[2] = 0u;
                        return true;
                    }
                cpu.gpr[2] = kErrorNotFound;
                return true;
            default:
                return false;
            }
        }

        void serviceAlarms()
        {
            if (alarms.empty() || servicingAlarms || alarms.begin()->first > totalCycles)
                return;
            servicingAlarms = true;
            try
            {
                while (!alarms.empty() && alarms.begin()->first <= totalCycles)
                {
                    const Alarm alarm = alarms.begin()->second;
                    alarms.erase(alarms.begin());
                    const uint32_t next = callFunction(alarm.handler, alarm.argument, 0u, 0u, 0u, alarm.gp, 100000u);
                    if (next != 0u)
                        alarms.emplace(totalCycles + next, alarm);
                }
            }
            catch (...)
            {
                servicingAlarms = false;
                throw;
            }
            servicingAlarms = false;
        }

        // MODLOAD module queries (INET, SMAP and DRTYSCKF look for loaded modules).
        bool dispatchModloadQuery(uint16_t ordinal, CpuState &cpu)
        {
            constexpr uint32_t kUnknownModule = static_cast<uint32_t>(-202);
            const uint32_t a0 = cpu.gpr[4], a1 = cpu.gpr[5], a2 = cpu.gpr[6], a3 = cpu.gpr[7];
            auto residentIds = [&](const std::string *name)
            {
                std::vector<int> ids;
                for (const auto &[id, module] : modules)
                    if (module.resident && (!name || iequals(module.moduleName, *name)))
                        ids.push_back(id);
                return ids;
            };
            auto writeIds = [&](const std::vector<int> &ids, uint32_t buffer, uint32_t capacity, uint32_t countOut)
            {
                uint32_t written = 0;
                for (int id : ids)
                {
                    if (written >= capacity)
                        break;
                    if (buffer)
                        write32(buffer + written * 4u, static_cast<uint32_t>(id));
                    ++written;
                }
                if (countOut)
                    write32(countOut, static_cast<uint32_t>(ids.size()));
                return written;
            };
            switch (ordinal)
            {
            case 16: // GetModuleIdList(int *buf, int size, int *count)
                cpu.gpr[2] = writeIds(residentIds(nullptr), a0, a1, a2);
                return true;
            case 18: // GetModuleIdListByName(name, int *buf, int size, int *count)
            {
                const std::string name = memory.readString(a0, 64u);
                cpu.gpr[2] = writeIds(residentIds(&name), a1, a2, a3);
                return true;
            }
            case 17: // ReferModuleStatus(id, ModuleStatus *)
            {
                const auto it = modules.find(static_cast<int>(a0));
                if (it == modules.end() || a1 == 0u)
                {
                    cpu.gpr[2] = kUnknownModule;
                    return true;
                }
                const Module &m = it->second;
                (void)zeroRam(a1, 96u);
                const std::string name = m.moduleName.substr(0, 55);
                (void)writeRam(a1, name.c_str(), name.size() + 1u);
                write16(a1 + 56u, m.version);
                write16(a1 + 58u, m.resident ? 3u : 0u); // flags: MSTF_RUNNING
                write32(a1 + 60u, static_cast<uint32_t>(m.id));
                write32(a1 + 64u, m.entry);
                write32(a1 + 68u, m.gp);
                write32(a1 + 72u, m.base);
                write32(a1 + 76u, m.size);
                cpu.gpr[2] = 0u;
                return true;
            }
            case 22: // SearchModuleByName(name)
            {
                const std::string name = memory.readString(a0, 64u);
                const auto ids = residentIds(&name);
                cpu.gpr[2] = ids.empty() ? kUnknownModule : static_cast<uint32_t>(ids.back());
                return true;
            }
            case 23: // SearchModuleByAddress(addr)
            {
                for (const auto &[id, module] : modules)
                    if (module.resident && a0 >= module.base && a0 < module.base + module.size)
                    {
                        cpu.gpr[2] = static_cast<uint32_t>(id);
                        return true;
                    }
                cpu.gpr[2] = kUnknownModule;
                return true;
            }
            default:
                return false;
            }
        }

        // Native EA sound mixer (iop_hle_routines.h). PS2X_IOP_HLE=0 turns it off;
        // PS2X_IOP_HLE=verify runs the guest code anyway and compares the RAM it leaves behind
        // with the native result, logging any difference.
        struct EaMixerVerify
        {
            bool active = false;
            uint32_t ra = 0, sp = 0;
            std::vector<uint8_t> entry, expected;
            uint32_t checked = 0, mismatched = 0, foreign = 0;
        } eaMixerVerify;

        bool runEaMixerHle(CpuState &cpu)
        {
            static const int mode = []
            {
                const char *env = std::getenv("PS2X_IOP_HLE");
                if (env && env[0] == '0')
                    return 0;
                if (env && std::strcmp(env, "verify") == 0)
                    return 2;
                return 1;
            }();
            if (mode == 0)
                return false;
            uint8_t *ram = memory.ramMutable().data();
            if (!hle::eaMixerMatches(ram))
                return false;
            if (mode == 2)
            {
                if (!eaMixerVerify.active)
                {
                    eaMixerVerify.entry.assign(ram, ram + IopMemory::RamSize);
                    eaMixerVerify.expected.assign(ram, ram + IopMemory::RamSize);
                    const uint32_t saved[5] = {cpu.gpr[16], cpu.gpr[17], cpu.gpr[18], cpu.gpr[19], cpu.gpr[20]};
                    hle::eaMixerStackFrame(eaMixerVerify.expected.data(), cpu.gpr[29], saved);
                    hle::eaMixer(eaMixerVerify.expected.data(), cpu.gpr[4], cpu.gpr[5]);
                    eaMixerVerify.ra = cpu.gpr[31];
                    eaMixerVerify.sp = cpu.gpr[29];
                    eaMixerVerify.active = true;
                }
                return false; // let the interpreter run the original
            }
            static bool s_logged = false;
            if (!s_logged)
            {
                s_logged = true;
                log(LogLevel::Info, "[IOP] native EA sound mixer active at 0x52D50");
            }
            const uint32_t saved[5] = {cpu.gpr[16], cpu.gpr[17], cpu.gpr[18], cpu.gpr[19], cpu.gpr[20]};
            hle::eaMixerStackFrame(ram, cpu.gpr[29], saved);
            hle::eaMixer(ram, cpu.gpr[4], cpu.gpr[5]);
            // Same register effects the caller can observe: return to ra, sp/s-registers unchanged.
            cpu.pc = cpu.gpr[31];
            cpu.branchPending = false;
            totalInstructions += hle::kEaMixerCycles;
            totalCycles += hle::kEaMixerCycles;
            return true;
        }

        // libsd accessors (hle::LibsdRoutine), called from an import stub whose guest target is
        // known: run natively with the guest's exact effects. Each SPU2 register access happens
        // at the IOP cycle the interpreter would reach it (the SPU2 catches up to that cycle), and
        // the call is charged the instructions the guest path takes. PS2X_IOP_HLE=0 runs the
        // guest code; PS2X_IOP_HLE=verify runs it too and compares the result (v0) with the
        // native one computed beforehand (setters: the register address; reads at the call cycle).
        struct LibsdVerify
        {
            bool active = false;
            uint32_t ra = 0;
            uint32_t sp = 0;
            uint32_t expected = 0;
            uint32_t expectedA0 = 0;
            uint32_t expectedA1 = 0;
            hle::LibsdRoutine routine = hle::LibsdRoutine::None;
            uint64_t checked[5] = {};
            uint64_t mismatched[5] = {}; // registers/addresses (must stay 0)
            uint64_t readsLater[5] = {}; // getters: the guest read the register later (timing)
        } libsdVerify;
        struct LibsdTargets
        {
            uint32_t generation = 0;
            struct Entry
            {
                hle::LibsdRoutine routine;
                uint32_t table; // register table pointer array
                uint32_t high;  // what the relocated lui loads
            };
            std::unordered_map<uint32_t, Entry> routines;
        } libsdTargets;
        uint64_t libsdNativeCalls = 0;

        static int libsdHleMode()
        {
            static const int mode = []
            {
                const char *only = std::getenv("PS2X_IOP_LIBSD"); // PS2X_IOP_LIBSD=1 turns them on (off
                if (!(only && only[0] == '1'))                    // by default: see iop_imports.cpp)
                    return 0;
                const char *env = std::getenv("PS2X_IOP_HLE");
                if (env && env[0] == '0')
                    return 0;
                if (env && std::strcmp(env, "verify") == 0)
                    return 2;
                return 1;
            }();
            return mode;
        }

        // Runs routine with a0/a1 from cpu; apply = false computes v0 only (no register writes,
        // SPU2 reads at the current cycle). Returns the instructions the guest path executes.
        uint32_t libsdExecute(CpuState &cpu, hle::LibsdRoutine routine, uint32_t table, uint32_t high, bool apply, uint32_t &result,
                             uint32_t *finalA0 = nullptr, uint32_t *finalA1 = nullptr)
        {
            struct Bus
            {
                IopMemory &memory;
                uint64_t &cycles;
                uint64_t start; // the routine's first instruction runs at this cycle
                bool apply;
                uint32_t lw(uint32_t address) { return memory.read32(address); }
                uint32_t io16(uint32_t address, uint32_t index)
                {
                    if (apply)
                        cycles = start + index;
                    return memory.read16(address);
                }
                void io16(uint32_t address, uint16_t value, uint32_t index)
                {
                    if (!apply)
                        return;
                    cycles = start + index;
                    memory.write16(address, value);
                }
            } bus{memory, totalCycles, totalCycles, apply};
            struct
            {
                std::array<uint32_t, 32> gpr;
                uint32_t hi, lo;
            } regs{cpu.gpr, cpu.hi, cpu.lo};
            const uint32_t count = hle::libsdRun(routine, regs, bus, table, high, 0u);
            result = regs.gpr[2];
            if (finalA0)
                *finalA0 = regs.gpr[4];
            if (finalA1)
                *finalA1 = regs.gpr[5];
            if (apply)
            {
                cpu.gpr = regs.gpr;
                cpu.hi = regs.hi;
                cpu.lo = regs.lo;
                totalCycles = bus.start + count;
            }
            return count;
        }

        bool runLibsdHle(CpuState &cpu, uint32_t target)
        {
            const int mode = libsdHleMode();
            if (mode == 0 || libsdVerify.active)
                return false;
            if (libsdTargets.generation != imports.generation())
            {
                libsdTargets.routines.clear();
                libsdTargets.generation = imports.generation();
            }
            auto known = libsdTargets.routines.find(target);
            if (known == libsdTargets.routines.end())
            {
                uint32_t table = 0, high = 0;
                const hle::LibsdRoutine routine = hle::libsdRoutineAt(memory.ram().data(), target, table, high);
                known = libsdTargets.routines.emplace(target, LibsdTargets::Entry{routine, table, high}).first;
                if (routine != hle::LibsdRoutine::None)
                {
                    char line[96];
                    std::snprintf(line, sizeof(line), "[IOP] native libsd routine %d at 0x%X (table 0x%X)",
                                  static_cast<int>(routine), target, table);
                    log(LogLevel::Info, line);
                }
            }
            const hle::LibsdRoutine routine = known->second.routine;
            if (routine == hle::LibsdRoutine::None)
                return false;
            const uint32_t table = known->second.table;
            const uint32_t high = known->second.high;
            if (mode == 2)
            {
                // Let the guest run; compare its v0 with the native result at its return
                uint32_t expected = 0;
                libsdExecute(cpu, routine, table, high, false, expected, &libsdVerify.expectedA0, &libsdVerify.expectedA1);
                libsdVerify.active = true;
                libsdVerify.ra = cpu.gpr[31];
                libsdVerify.sp = cpu.gpr[29];
                libsdVerify.expected = expected;
                libsdVerify.routine = routine;
                return false;
            }
            // The stub (jr ra; li zero, n) counts as one instruction, then the routine's
            ++totalInstructions;
            ++totalCycles;
            uint32_t result = 0;
            const uint32_t count = libsdExecute(cpu, routine, table, high, true, result);
            totalInstructions += count;
            cpu.pc = cpu.gpr[31];
            cpu.branchPending = false;
            ++libsdNativeCalls;
            return true;
        }

        void finishLibsdVerify(const CpuState &cpu)
        {
            libsdVerify.active = false;
            const int r = static_cast<int>(libsdVerify.routine);
            ++libsdVerify.checked[r];
            const bool getter = libsdVerify.routine == hle::LibsdRoutine::GetParam || libsdVerify.routine == hle::LibsdRoutine::GetAddr;
            // a0/a1 end up holding the register address (or derived values) in every routine
            const bool registersMatch = cpu.gpr[4] == libsdVerify.expectedA0 && cpu.gpr[5] == libsdVerify.expectedA1;
            const bool resultMatch = cpu.gpr[2] == libsdVerify.expected;
            const bool mismatch = !registersMatch || (!getter && !resultMatch);
            if (mismatch)
                ++libsdVerify.mismatched[r];
            else if (!resultMatch)
                ++libsdVerify.readsLater[r];
            static uint32_t s_reports = 0;
            uint64_t total = 0;
            for (uint64_t value : libsdVerify.checked)
                total += value;
            if ((mismatch && s_reports < 40u) || total % 50000u == 1u)
            {
                if (mismatch)
                    ++s_reports;
                char line[320];
                std::snprintf(line, sizeof(line),
                              "[IOP hle verify] libsd %s: a0 %08x/%08x a1 %08x/%08x v0 %08x/%08x (guest/native); checked set/get param %llu/%llu, set/get addr %llu/%llu; "
                              "mismatched %llu/%llu/%llu/%llu; getter read later %llu/%llu",
                              mismatch ? "MISMATCH" : "ok", cpu.gpr[4], libsdVerify.expectedA0, cpu.gpr[5], libsdVerify.expectedA1, cpu.gpr[2], libsdVerify.expected,
                              (unsigned long long)libsdVerify.checked[1], (unsigned long long)libsdVerify.checked[2],
                              (unsigned long long)libsdVerify.checked[3], (unsigned long long)libsdVerify.checked[4],
                              (unsigned long long)libsdVerify.mismatched[1], (unsigned long long)libsdVerify.mismatched[2],
                              (unsigned long long)libsdVerify.mismatched[3], (unsigned long long)libsdVerify.mismatched[4],
                              (unsigned long long)libsdVerify.readsLater[2], (unsigned long long)libsdVerify.readsLater[4]);
                log(LogLevel::Info, line);
            }
        }

        void finishEaMixerVerify()
        {
            eaMixerVerify.active = false;
            const uint8_t *ram = memory.ram().data();
            // A difference counts against the mixer only where the native code wrote (expected
            // differs from the entry snapshot) or where the guest code changed a byte the native
            // code left alone at a mixer address; other bytes changed meanwhile (interrupt
            // handlers, DMA during the interpreted call) are reported separately as "foreign".
            uint32_t diffs = 0, first = 0, foreignBytes = 0;
            for (uint32_t i = 0; i < IopMemory::RamSize; ++i)
            {
                if (ram[i] == eaMixerVerify.expected[i])
                    continue;
                if (eaMixerVerify.expected[i] != eaMixerVerify.entry[i])
                {
                    if (!diffs)
                        first = i;
                    ++diffs;
                }
                else
                {
                    ++foreignBytes;
                }
            }
            ++eaMixerVerify.checked;
            if (diffs)
                ++eaMixerVerify.mismatched;
            if (foreignBytes)
                ++eaMixerVerify.foreign;
            if (diffs || eaMixerVerify.checked % 1000u == 1u)
            {
                char line[200];
                std::snprintf(line, sizeof(line), "[IOP hle verify] call %u: %u mixer bytes differ (first 0x%X), %u foreign; totals %u/%u mismatched, %u with foreign writes",
                              eaMixerVerify.checked, diffs, first, foreignBytes, eaMixerVerify.mismatched, eaMixerVerify.checked, eaMixerVerify.foreign);
                log(LogLevel::Info, line);
            }
        }

        // Native EA voice loop body (hle::eaVoiceIteration), one voice per call from the loop
        // head; iterations that call the driver's 0x54F88 stay interpreted. Every SPU2 access
        // happens at the IOP cycle the interpreter reaches it, and the iteration is charged the
        // instructions the guest path takes. An interrupt the interpreter would take inside the
        // iteration (SPU2/DMA completion found by the per-instruction service) is taken after it.
        // PS2X_IOP_EAVOICES=0 (or PS2X_IOP_HLE=0) runs the guest code; PS2X_IOP_HLE=verify runs
        // it too, recording its SPU2 accesses, and then replays the native iteration on the entry
        // state: registers, the memory it reads and writes (the whole RAM every 256 checks) and
        // the SPU2 accesses with their values and cycles must come out identical.
        struct EaVoiceTargets
        {
            uint32_t generation = 0;
            bool ready = false;
            uint32_t target[4] = {}; // the libsd routines its stubs reach
            hle::EaVoiceLibsd libsd{};
            uint64_t native = 0, driver = 0;
        } eaVoice;
        struct EaVoiceVerify
        {
            bool active = false;
            bool foreign = false; // other code ran inside the interpreted iteration
            bool full = false;
            const CpuState *cpu = nullptr;
            CpuState entry{};
            uint64_t startCycles = 0, startInstructions = 0;
            struct Range
            {
                uint32_t address, size, offset; // physical, into bytes
            };
            std::vector<Range> ranges;
            std::vector<uint8_t> bytes;
            std::vector<uint8_t> ram; // full entry RAM (every 256 checks)
            std::vector<Spu2::Access> trace;
            uint64_t checked = 0, mismatched = 0, foreignChecks = 0, driver = 0;
            uint32_t reports = 0;
        } eaVoiceVerify;

        static int eaVoiceMode()
        {
            static const int mode = []
            {
                const char *only = std::getenv("PS2X_IOP_EAVOICES");
                if (only && only[0] == '0')
                    return 0;
                const char *env = std::getenv("PS2X_IOP_HLE");
                if (env && env[0] == '0')
                    return 0;
                if (env && std::strcmp(env, "verify") == 0)
                    return 2;
                return 1;
            }();
            return mode;
        }

        // The loop and the four libsd routines it reaches through its import stubs, word for word.
        bool eaVoiceReady()
        {
            const uint8_t *ram = memory.ram().data();
            if (eaVoice.generation != imports.generation())
            {
                eaVoice.generation = imports.generation();
                eaVoice.ready = false;
                if (!hle::eaVoiceLoopMatches(ram))
                    return false;
                bool ok = true;
                for (int i = 0; i < 4 && ok; ++i)
                {
                    const auto call = imports.decode(hle::kEaVoiceStubs[i]);
                    ok = call && iequals(call->library, "libsd") && call->ordinal == hle::kEaVoiceStubExports[i];
                    const uint32_t target = ok ? imports.resolve(call->library, call->ordinal, call->version) : 0u;
                    eaVoice.target[i] = target;
                    ok = ok && target != 0u &&
                         hle::libsdRoutineAt(ram, target, eaVoice.libsd.table[i], eaVoice.libsd.high[i]) == hle::kEaVoiceStubRoutines[i];
                }
                eaVoice.ready = ok;
                char line[128];
                std::snprintf(line, sizeof(line), "[IOP] EA voice loop at 0x%X: %s (libsd table 0x%X)", hle::kEaVoiceLoopAddress,
                              ok ? (eaVoiceMode() == 2 ? "verifying" : "native") : "libsd not as expected, interpreted", eaVoice.libsd.table[0]);
                log(LogLevel::Info, line);
            }
            return eaVoice.ready;
        }

        // Guest machine for hle::eaVoiceIteration: the IOP itself (SPU2 accesses at their cycle).
        struct EaVoiceBus
        {
            IopMemory &memory;
            uint64_t &cycles;
            uint64_t start;
            uint32_t lw(uint32_t address) { return memory.read32(address); }
            uint32_t lhu(uint32_t address) { return memory.read16(address); }
            uint32_t lbu(uint32_t address) { return memory.read8(address); }
            void sw(uint32_t address, uint32_t value) { memory.write32(address, value); }
            void sh(uint32_t address, uint16_t value) { memory.write16(address, value); }
            void sb(uint32_t address, uint8_t value) { memory.write8(address, value); }
            uint32_t io16(uint32_t address, uint32_t index)
            {
                cycles = start + index;
                return memory.read16(address);
            }
            void io16(uint32_t address, uint16_t value, uint32_t index)
            {
                cycles = start + index;
                memory.write16(address, value);
            }
        };

        bool runEaVoiceHle(CpuState &cpu)
        {
            const int mode = eaVoiceMode();
            if (mode == 0 || eaVoiceVerify.active || cpu.branchPending || cpu.pendingLoad)
                return false;
            const uint8_t *ram = memory.ram().data();
            if (!eaVoiceReady())
                return false;
            if (cpu.gpr[19] == 0u) // each call of the update: the code is still the same
            {
                bool same = hle::eaVoiceLoopMatches(ram);
                for (int i = 0; i < 4 && same; ++i)
                {
                    uint32_t table = 0, high = 0;
                    same = hle::libsdRoutineAt(ram, eaVoice.target[i], table, high) == hle::kEaVoiceStubRoutines[i] &&
                           table == eaVoice.libsd.table[i];
                }
                if (!same)
                {
                    eaVoice.generation = 0; // look again
                    return false;
                }
            }
            const uint32_t sp = cpu.gpr[29];
            const uint32_t s1 = memory.read32(sp + 0x20u) + hle::kEaVoiceShadow;
            const uint32_t slot = memory.read32(sp + 0x1Cu);
            if (cpu.gpr[19] >= 48u || ((cpu.gpr[16] | sp | s1 | slot) & 3u) != 0u)
                return false;
            EaVoiceBus bus{memory, totalCycles, totalCycles};
            if (hle::eaVoiceCallsDriver(cpu, bus))
            {
                ++(mode == 2 ? eaVoiceVerify.driver : eaVoice.driver);
                return false;
            }
            if (mode == 2)
            {
                startEaVoiceVerify(cpu, s1, slot);
                return false; // the interpreter runs it
            }
            const uint64_t start = totalCycles;
            const uint32_t count = hle::eaVoiceIteration(cpu, bus, eaVoice.libsd);
            totalCycles = start + count;
            totalInstructions += count;
            cpu.branchPending = false;
            if (++eaVoice.native % 500000u == 0u)
            {
                char line[128];
                std::snprintf(line, sizeof(line), "[IOP] EA voice loop: %llu voices native, %llu interpreted (driver call)",
                              (unsigned long long)eaVoice.native, (unsigned long long)eaVoice.driver);
                log(LogLevel::Info, line);
            }
            return true;
        }

        void startEaVoiceVerify(const CpuState &cpu, uint32_t s1, uint32_t slot)
        {
            EaVoiceVerify &v = eaVoiceVerify;
            v.active = true;
            v.foreign = false;
            v.cpu = &cpu;
            v.entry = cpu;
            v.startCycles = totalCycles;
            v.startInstructions = totalInstructions;
            v.ranges.clear();
            v.bytes.clear();
            // What the iteration reads: its record, shadow, flag bytes, stack slots, libsd's table
            // (its own words, the slot and NAX state words it writes are compared after)
            const auto keep = [&](uint32_t address, uint32_t size)
            {
                const uint32_t phys = IopMemory::physicalAddress(address);
                v.ranges.push_back({phys, size, static_cast<uint32_t>(v.bytes.size())});
                for (uint32_t i = 0; i < size; ++i)
                    v.bytes.push_back(memory.read8(phys + i));
            };
            keep(cpu.gpr[16], 8u);
            keep(s1, 8u);
            keep(cpu.gpr[30] - 1u, 2u);
            keep(cpu.gpr[29] + 0x10u, 0x14u);
            keep(eaVoice.libsd.table[0], 0x400u);
            keep(slot, 4u);
            keep(hle::kEaVoiceState + memory.read32(cpu.gpr[29] + 0x20u) + 0x3Cu, 4u);
            v.full = v.checked % 256u == 0u;
            if (v.full)
                v.ram.assign(memory.ram().begin(), memory.ram().end());
            v.trace.clear();
            memory.spu2().setTrace(&v.trace);
        }

        // Replays the native iteration on the entry state, SPU2 reads answered from the trace.
        struct EaVoiceReplayBus
        {
            EaVoiceVerify &v;
            uint64_t start;
            size_t next = 0;
            std::vector<std::pair<uint32_t, uint8_t>> writes;
            bool outside = false; // read memory it was not expected to
            std::string problem;
            uint8_t byte(uint32_t address)
            {
                const uint32_t phys = IopMemory::physicalAddress(address);
                for (auto it = writes.rbegin(); it != writes.rend(); ++it)
                    if (it->first == phys)
                        return it->second;
                for (const EaVoiceVerify::Range &range : v.ranges)
                    if (phys >= range.address && phys - range.address < range.size)
                        return v.bytes[range.offset + (phys - range.address)];
                outside = true;
                return 0u;
            }
            void put(uint32_t address, uint32_t value, uint32_t size)
            {
                const uint32_t phys = IopMemory::physicalAddress(address);
                for (uint32_t i = 0; i < size; ++i)
                    writes.emplace_back(phys + i, static_cast<uint8_t>(value >> (8u * i)));
            }
            uint32_t lw(uint32_t a) { return byte(a) | byte(a + 1u) << 8 | byte(a + 2u) << 16 | static_cast<uint32_t>(byte(a + 3u)) << 24; }
            uint32_t lhu(uint32_t a) { return byte(a) | byte(a + 1u) << 8; }
            uint32_t lbu(uint32_t a) { return byte(a); }
            void sw(uint32_t a, uint32_t value) { put(a, value, 4u); }
            void sh(uint32_t a, uint16_t value) { put(a, value, 2u); }
            void sb(uint32_t a, uint8_t value) { put(a, value, 1u); }
            const Spu2::Access *access(uint32_t address, bool write, uint32_t index)
            {
                const uint32_t phys = IopMemory::physicalAddress(address);
                const Spu2::Access *recorded = next < v.trace.size() ? &v.trace[next] : nullptr;
                ++next;
                if (problem.empty() && (!recorded || recorded->phys != phys || recorded->write != write || recorded->cycle != start + index))
                {
                    char line[160];
                    std::snprintf(line, sizeof(line), "SPU2 %s %X at +%u, guest %s %X at +%lld", write ? "write" : "read", phys, index,
                                  recorded ? (recorded->write ? "write" : "read") : "nothing", recorded ? recorded->phys : 0u,
                                  recorded ? static_cast<long long>(recorded->cycle - start) : -1ll);
                    problem = line;
                }
                return recorded;
            }
            uint32_t io16(uint32_t address, uint32_t index)
            {
                const Spu2::Access *recorded = access(address, false, index);
                return recorded ? recorded->value : 0u;
            }
            void io16(uint32_t address, uint16_t value, uint32_t index)
            {
                const Spu2::Access *recorded = access(address, true, index);
                if (problem.empty() && recorded && recorded->value != value)
                {
                    char line[96];
                    std::snprintf(line, sizeof(line), "SPU2 write %X = %04x at +%u, guest wrote %04x", recorded->phys, value, index, recorded->value);
                    problem = line;
                }
            }
        };

        void finishEaVoiceVerify(const CpuState &cpu)
        {
            EaVoiceVerify &v = eaVoiceVerify;
            v.active = false;
            memory.spu2().setTrace(nullptr);
            EaVoiceReplayBus bus{v, v.startCycles};
            CpuState native = v.entry;
            const uint32_t count = hle::eaVoiceIteration(native, bus, eaVoice.libsd);
            std::string problem = bus.problem;
            const auto fail = [&](const char *what)
            {
                if (problem.empty())
                    problem = what;
            };
            if (count == 0u)
                fail("native would call the driver");
            if (bus.outside)
                fail("native read memory outside the snapshot");
            if (bus.next != v.trace.size())
            {
                char line[96];
                std::snprintf(line, sizeof(line), "native made %zu SPU2 accesses, guest %zu", bus.next, v.trace.size());
                fail(line);
            }
            for (uint32_t i = 0; i < 32u && problem.empty(); ++i)
                if (native.gpr[i] != cpu.gpr[i])
                {
                    char line[96];
                    std::snprintf(line, sizeof(line), "r%u %08x, guest %08x", i, native.gpr[i], cpu.gpr[i]);
                    fail(line);
                }
            if (native.hi != cpu.hi || native.lo != cpu.lo || native.pc != cpu.pc)
                fail("hi/lo/pc differ");
            if (!v.foreign && (totalCycles - v.startCycles != count || totalInstructions - v.startInstructions != count))
            {
                char line[96];
                std::snprintf(line, sizeof(line), "native %u cycles, guest %llu", count, (unsigned long long)(totalCycles - v.startCycles));
                fail(line);
            }
            const uint8_t *ram = memory.ram().data();
            for (const auto &[phys, value] : bus.writes)
                if (problem.empty() && bus.byte(phys) != ram[phys])
                {
                    char line[96];
                    std::snprintf(line, sizeof(line), "byte %X = %02x, guest %02x", phys, bus.byte(phys), ram[phys]);
                    fail(line);
                }
            const auto written = [&](uint32_t phys)
            {
                for (const auto &entry : bus.writes)
                    if (entry.first == phys)
                        return true;
                return false;
            };
            for (const EaVoiceVerify::Range &range : v.ranges)
                for (uint32_t i = 0; i < range.size && problem.empty(); ++i)
                    if (!written(range.address + i) && ram[range.address + i] != v.bytes[range.offset + i])
                        fail("guest changed a byte native left alone");
            if (v.full)
                for (uint32_t i = 0; i < IopMemory::RamSize && problem.empty(); ++i)
                    if (ram[i] != v.ram[i] && !written(i))
                    {
                        char line[96];
                        std::snprintf(line, sizeof(line), "guest changed %X (native did not)", i);
                        fail(line);
                    }
            ++v.checked;
            if (v.foreign)
                ++v.foreignChecks;
            const bool mismatch = !problem.empty() && !v.foreign;
            if (mismatch)
                ++v.mismatched;
            if ((!problem.empty() && v.reports < 40u) || v.checked % 20000u == 1u)
            {
                if (!problem.empty())
                    ++v.reports;
                char line[320];
                std::snprintf(line, sizeof(line), "[IOP hle verify] EA voice %u (s3 %u): %s%s; totals %llu checked, %llu mismatched, %llu with other code inside, %llu left to the guest (driver call)",
                              v.entry.gpr[19], v.entry.gpr[19], problem.empty() ? "ok" : (v.foreign ? "differs (other code ran inside): " : "MISMATCH: "), problem.c_str(),
                              (unsigned long long)v.checked, (unsigned long long)v.mismatched, (unsigned long long)v.foreignChecks, (unsigned long long)v.driver);
                log(LogLevel::Info, line);
            }
        }

        bool step(CpuState &cpu)
        {
            if (cpu.stopped)
                return false;
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            if (physicalAddress(cpu.pc) >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
            {
                if (eaVoiceVerify.active)
                    eaVoiceVerify.foreign = true;
                return true;
            }
            if (!traceReturns.empty())
            {
                if (const auto pending = traceReturns.find(cpu.pc); pending != traceReturns.end())
                {
                    char line[160];
                    std::snprintf(line, sizeof(line), "[IOP import] %s returned %x (v1=%x)", pending->second.c_str(),
                                  cpu.gpr[2], cpu.gpr[3]);
                    log(LogLevel::Info, line);
                    traceReturns.erase(pending);
                }
            }

            if (cpu.pc == hle::kEaMixerAddress && runEaMixerHle(cpu))
                return true;
            if (eaMixerVerify.active && cpu.pc == eaMixerVerify.ra && cpu.gpr[29] == eaMixerVerify.sp)
                finishEaMixerVerify();
            if (libsdVerify.active && cpu.pc == libsdVerify.ra && cpu.gpr[29] == libsdVerify.sp)
                finishLibsdVerify(cpu);
            if (eaVoiceVerify.active)
            {
                if ((cpu.pc == hle::kEaVoiceLoopAddress || cpu.pc == hle::kEaVoiceLoopExit) && &cpu == eaVoiceVerify.cpu &&
                    cpu.gpr[29] == eaVoiceVerify.entry.gpr[29] && !cpu.branchPending)
                    finishEaVoiceVerify(cpu);
                else if (totalCycles - eaVoiceVerify.startCycles > 4000000u) // never came back (thread gone)
                {
                    eaVoiceVerify.active = false;
                    memory.spu2().setTrace(nullptr);
                }
            }
            if (cpu.pc == hle::kEaVoiceLoopAddress && runEaVoiceHle(cpu))
                return true;

            if (IopImportRegistry::CachedImport *cachedImport = imports.decodeCached(cpu.pc))
            {
                // PS2X_IOP_IMPORT_TRACE=1: log every import call (HLE or guest library) with its
                // arguments and result, up to 20000 lines.
                // PS2X_IOP_IMPORT_TRACE=lo-hi (hex) limits it to callers (ra) in that range.
                static uint32_t s_traceLo = 0u, s_traceHi = 0u;
                static const bool s_traceImports = []
                {
                    const char *value = std::getenv("PS2X_IOP_IMPORT_TRACE");
                    if (!value || !*value || *value == '0')
                        return false;
                    unsigned lo = 0, hi = 0;
                    if (std::sscanf(value, "%x-%x", &lo, &hi) == 2)
                    {
                        s_traceLo = lo;
                        s_traceHi = hi;
                    }
                    else
                        s_traceHi = 0xFFFFFFFFu;
                    return true;
                }();
                // A guest library already reached from this stub: straight there
                if (!s_traceImports && cachedImport->guestTarget != 0u && cachedImport->targetGeneration == imports.generation())
                {
                    if (runLibsdHle(cpu, cachedImport->guestTarget))
                        return true;
                    ++totalInstructions;
                    ++totalCycles;
                    cpu.pc = cachedImport->guestTarget;
                    cpu.branchPending = false;
                    return true;
                }
                const IopImportCall importCall = cachedImport->call; // dispatching may load modules (and drop the cache)
                const IopImportCall *import = &importCall;
                const uint32_t stubPc = cpu.pc;
                const uint32_t traceArgs[4] = {cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], cpu.gpr[7]};
                const uint32_t traceRa = cpu.gpr[31];
                const uint64_t importStart = ps2xStatTicks();
                const ImportDisposition disposition = dispatchImport(*import, cpu);
                g_iopStatImportTicks += ps2xStatTicks() - importStart;
                if (disposition == ImportDisposition::JumpToGuest && !isHleLibrary(import->library))
                {
                    if (IopImportRegistry::CachedImport *again = imports.decodeCached(stubPc))
                    {
                        again->guestTarget = cpu.pc;
                        again->targetGeneration = imports.generation();
                    }
                }
                // PS2X_IOP_IMPORT_TRACE_SKIP="thbase,thevent": libraries left out of the trace.
                static const std::string s_traceSkip = []
                {
                    const char *value = std::getenv("PS2X_IOP_IMPORT_TRACE_SKIP");
                    return std::string(",") + (value ? value : "") + ",";
                }();
                const bool traceSkipped = s_traceSkip.size() > 2u &&
                                          s_traceSkip.find("," + import->library + ",") != std::string::npos;
                if (s_traceImports && !traceSkipped && (traceRa & 0x1FFFFFFFu) >= s_traceLo && (traceRa & 0x1FFFFFFFu) < s_traceHi)
                {
                    static uint32_t s_traceLines = 0;
                    if (s_traceLines++ < 20000u)
                    {
                        char line[256];
                        std::snprintf(line, sizeof(line), "[IOP import] %s:%u(%x,%x,%x,%x) ra=%x -> %s%x",
                                      import->library.c_str(), static_cast<unsigned>(import->ordinal),
                                      traceArgs[0], traceArgs[1], traceArgs[2], traceArgs[3], traceRa,
                                      disposition == ImportDisposition::JumpToGuest ? "guest@" : "",
                                      disposition == ImportDisposition::JumpToGuest ? cpu.pc : cpu.gpr[2]);
                        log(LogLevel::Info, line);
                        // Guest library: report the result when execution comes back to ra.
                        if (disposition == ImportDisposition::JumpToGuest && traceReturns.size() < 256u)
                            traceReturns[traceRa] = import->library + ":" + std::to_string(import->ordinal);
                    }
                }
                ++totalInstructions;
                ++totalCycles;
                if (disposition == ImportDisposition::JumpToGuest)
                    return true;
                cpu.pc = cpu.gpr[31];
                cpu.branchPending = false;
                return !cpu.stopped;
            }

            const bool running = cpuCore.executeInstruction(cpu);
            schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            return running;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            CpuState *previous = activeCpu;
            activeCpu = &cpu;
            if (eaVoiceVerify.active && &cpu != eaVoiceVerify.cpu)
                eaVoiceVerify.foreign = true;
            const uint64_t start = totalInstructions;
            // PS2X_IOP_PC_STATS=1: sample the IOP pc every 1024 instructions, print the hottest
            // addresses every 5 s (which IRX code keeps the IOP busy).
            static const bool s_pcStats = [] { const char *e = std::getenv("PS2X_IOP_PC_STATS"); return e && *e == '1'; }();
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                if (s_pcStats && (totalInstructions & 1023u) == 0u)
                {
                    static std::unordered_map<uint32_t, uint32_t> s_hits, s_ras, s_threads;
                    static auto s_last = std::chrono::steady_clock::now();
                    ++s_hits[cpu.pc & ~0xFu];
                    ++s_ras[cpu.gpr[31]];
                    if (const IopThread *thread = kernel.currentThread())
                        ++s_threads[static_cast<uint32_t>(thread->id) << 24 | (thread->entry & 0xFFFFFFu)];
                    if (std::chrono::steady_clock::now() - s_last >= std::chrono::seconds(5))
                    {
                        std::vector<std::pair<uint32_t, uint32_t>> sorted(s_hits.begin(), s_hits.end());
                        std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                        uint64_t total = 0;
                        for (const auto &entry : sorted)
                            total += entry.second;
                        std::fprintf(stderr, "[iop:pc] %llu samples:", static_cast<unsigned long long>(total));
                        for (size_t i = 0; i < sorted.size() && i < 12u; ++i)
                            std::fprintf(stderr, " %05X=%u", sorted[i].first, sorted[i].second);
                        std::fprintf(stderr, "\n");
                        for (auto *map : {&s_ras, &s_threads})
                        {
                            std::vector<std::pair<uint32_t, uint32_t>> top(map->begin(), map->end());
                            std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                            std::fprintf(stderr, map == &s_ras ? "[iop:ra]" : "[iop:thread id<<24|entry]");
                            for (size_t i = 0; i < top.size() && i < 10u; ++i)
                                std::fprintf(stderr, " %08X=%u", top[i].first, top[i].second);
                            std::fprintf(stderr, "\n");
                            map->clear();
                        }
                        s_hits.clear();
                        s_last = std::chrono::steady_clock::now();
                    }
                }
                if (!step(cpu))
                    break;
                // The SPU2 also advances inside long runs (e.g. a driver busy-waiting in an RPC handler
                // for its DMA-completion interrupt), one 48 kHz sample at a time.
                if (totalCycles - lastSpu2Service >= Spu2::kIopCyclesPerSample)
                    serviceSpu2();
                if (!servicingDmaInterrupts && !pendingDmaInterrupts.empty())
                    servicePendingDmaInterrupts();
                if (!servicingGuestCallbacks && !pendingGuestCallbacks.empty())
                    servicePendingGuestCallbacks();
            }
            activeCpu = previous;
            return static_cast<uint32_t>(totalInstructions - start);
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            if (depth < kCallStackCapacity)
            {
                const uint32_t stackTop = kCallStackLimit - depth * kCallStackSize;
                cpu.gpr[29] = stackTop - 32u;
            }
            else if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
            {
                // Extremely deep re-entrancy borrows unused space below the
                // suspended caller's live frame. Stack growth remains away
                // from the caller, so its saved registers stay intact.
                cpu.gpr[29] = (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            }
            else
            {
                cpu.gpr[29] = kCallStackBase - 32u;
            }
            cpu.gpr[31] = kCallReturnSentinel;
            const uint32_t executed = runCpu(cpu, budget);
            if (cpu.yielded || (!cpu.stopped && executed >= budget))
            {
                static uint32_t s_cutLogs = 0;
                if (s_cutLogs < 32u)
                {
                    ++s_cutLogs;
                    std::ostringstream out;
                    out << "[IOP] synchronous call 0x" << std::hex << address << " cut at pc=0x" << cpu.pc
                        << " ra=0x" << cpu.gpr[31] << std::dec << " reason=" << (cpu.yielded ? "blocked" : "budget")
                        << " executed=" << executed;
                    log(LogLevel::Warning, out.str());
                }
            }
            return cpu.gpr[2];
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget);
        }

        // Not that good to use exception handling for control flow but will do for now
        void servicePendingDmaInterrupts()
        {
            if (servicingDmaInterrupts || pendingDmaInterrupts.empty())
                return;

            servicingDmaInterrupts = true;

            std::vector<int> completed;
            for (auto it = pendingDmaInterrupts.begin(); it != pendingDmaInterrupts.end();)
            {
                if (it->second > totalCycles)
                {
                    ++it;
                    continue;
                }
                completed.push_back(it->first);
                it = pendingDmaInterrupts.erase(it);
            }
            try
            {
                for (const int irq : completed)
                {
                    const bool dispatched = intrman.dispatchInterrupt(irq, *this);
                    static uint32_t s_irqLogs = 0;
                    if (s_irqLogs < 16u)
                    {
                        ++s_irqLogs;
                        std::ostringstream out;
                        out << "[IOP] DMA irq=0x" << std::hex << irq << std::dec << " dispatched=" << dispatched;
                        log(LogLevel::Info, out.str());
                    }
                }
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }

        void servicePendingGuestCallbacks()
        {
            if (servicingGuestCallbacks || pendingGuestCallbacks.empty())
                return;

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                    break;
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            try
            {
                for (const ScheduledGuestCallback &callback : callbacks)
                {
                    if (callback.function != 0u)
                    {
                        (void)callFunction(callback.function,
                                           callback.argument,
                                           0u,
                                           0u,
                                           0u,
                                           callback.gp,
                                           100000u);
                    }
                }
            }
            catch (...)
            {
                servicingGuestCallbacks = false;
                throw;
            }
            servicingGuestCallbacks = false;
        }

        // Mixes SPU2 output up to the current IOP time and turns its address IRQ into an IOP
        // interrupt (line 9), delivered through the same path as the SPU2 DMA interrupts.
        void serviceSpu2()
        {
            lastSpu2Service = totalCycles;
            Spu2 &spu2 = memory.spu2();
            spu2.setClock(&totalCycles);
            spu2.advanceTo(totalCycles);
            if (spu2.takeIrq() && pendingDmaInterrupts.find(Spu2::kIrqLine) == pendingDmaInterrupts.end())
                pendingDmaInterrupts[Spu2::kIrqLine] = totalCycles;
            for (int core = 0; core < 2; ++core)
            {
                if (!spu2.takeDmaDone(core))
                    continue;
                memory.finishSpu2Dma(core);
                pendingDmaInterrupts[IopMemory::spu2DmaIrq(core)] = totalCycles;
            }
        }

        // DEV9 (network adapter): received frames and register writes raise the SPEED interrupt
        // (INTC line 13). It is level triggered: while cause & mask stays set after the handler
        // ran (e.g. it was disabled at that moment), raise it again after a short delay.
        void serviceDev9()
        {
            if (!Dev9::enabled() || servicingDev9)
                return;
            Dev9 &dev9 = memory.dev9();
            if (const auto delay = dev9.poll())
            {
                const uint64_t due = totalCycles + *delay;
                if (!dev9IrqDue || due < *dev9IrqDue)
                    dev9IrqDue = due;
            }
            if (!dev9IrqDue && dev9.irqLevel() && totalCycles - dev9LastDispatch >= kDev9IrqRetryCycles)
                dev9IrqDue = totalCycles;
            if (!dev9IrqDue || *dev9IrqDue > totalCycles)
                return;
            dev9IrqDue.reset();
            if (!dev9.irqLevel())
                return;
            dev9LastDispatch = totalCycles;
            servicingDev9 = true;
            try
            {
                const bool dispatched = intrman.dispatchInterrupt(Dev9::kIrqLine, *this);
                static const bool s_log = []
                {
                    const char *value = std::getenv("PS2X_NET_LOG");
                    return value && std::atoi(value) >= 2;
                }();
                if (s_log)
                    std::fprintf(stderr, "[dev9] irq 13 dispatched=%d level-after=%d\n", dispatched ? 1 : 0,
                                 dev9.irqLevel() ? 1 : 0);
            }
            catch (...)
            {
                servicingDev9 = false;
                throw;
            }
            servicingDev9 = false;
        }

        void runCycles(uint64_t cycles) noexcept
        {
            try
            {
                // Absolute target: work that overshoots a slice (the native EA mixer charges its
                // ~11.5k cycles at once) is taken off the next slices. Relative targets let the IOP
                // run ~3% ahead of the EE during FMVs, so the SPU2 played the video's sound faster
                // than the game delivered it and the sound driver repeated blocks (a buzz).
                iopTargetCycles += cycles;
                if (iopTargetCycles + kMaxIopLeadCycles < totalCycles || totalCycles + kMaxIopLeadCycles < iopTargetCycles)
                    iopTargetCycles = totalCycles + cycles; // far apart (reset, long stall): resync
                const uint64_t target = iopTargetCycles;
                while (totalCycles < target)
                {
                    serviceDev9();
                    serviceAlarms();
                    {
                        const uint64_t spuStart = ps2xStatTicks();
                        serviceSpu2();
                        g_iopStatSpu2Ticks += ps2xStatTicks() - spuStart;
                    }
                    servicePendingDmaInterrupts();
                    servicePendingGuestCallbacks();
                    timrman.serviceDue(totalCycles, *this);
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                    {
                        uint64_t nextWake = kernel.nextWakeCycle(target);
                        for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                            nextWake = std::min(nextWake, completionCycle);
                        if (!pendingGuestCallbacks.empty())
                            nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                        nextWake = timrman.nextEventCycle(nextWake);
                        if (dev9IrqDue)
                            nextWake = std::min(nextWake, *dev9IrqDue);
                        if (!alarms.empty())
                            nextWake = std::min(nextWake, alarms.begin()->first);
                        totalCycles = std::max(totalCycles + 1u, std::min(target, nextWake));
                        continue;
                    }
                    const uint64_t before = totalCycles;
                    const uint64_t cpuStart = ps2xStatTicks();
                    runCpu(next->cpu, static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles)));
                    g_iopStatCpuTicks += ps2xStatTicks() - cpuStart;
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (totalCycles == before)
                        ++totalCycles;
                }
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return result;
            }
            if (!loaded.relocationsComplete)
                log(LogLevel::Warning, "[IOP] one or more IRX relocations were unsupported");

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;
            module.moduleName = loaded.moduleName;
            module.version = loaded.moduleVersion;

            // Like MODLOAD: argv[0] = module path, argv[1..] = the NUL-separated argument strings.
            std::vector<std::string> argvStrings{module.path};
            if (arguments && argumentSize)
            {
                const char *text = static_cast<const char *>(arguments);
                size_t start = 0;
                for (size_t i = 0; i <= argumentSize; ++i)
                {
                    if (i == argumentSize || text[i] == '\0')
                    {
                        if (i > start)
                            argvStrings.emplace_back(text + start, i - start);
                        start = i + 1;
                    }
                }
            }
            uint32_t stringBytes = 0u;
            for (const std::string &s : argvStrings)
                stringBytes += static_cast<uint32_t>(s.size()) + 1u;
            const uint32_t pointerBytes = static_cast<uint32_t>(argvStrings.size() + 1u) * 4u;
            const uint32_t args = allocate(pointerBytes + stringBytes, 16u);
            if (args)
            {
                uint32_t cursor = args + pointerBytes;
                for (size_t i = 0; i < argvStrings.size(); ++i)
                {
                    write32(args + static_cast<uint32_t>(i) * 4u, cursor);
                    writeRam(cursor, argvStrings[i].c_str(), argvStrings[i].size() + 1u);
                    cursor += static_cast<uint32_t>(argvStrings[i].size()) + 1u;
                }
                write32(args + static_cast<uint32_t>(argvStrings.size()) * 4u, 0u);
            }
            const uint32_t argc = args ? static_cast<uint32_t>(argvStrings.size()) : 0u;
            const uint32_t startResult = callFunction(module.entry, argc, args, 0u, 0u, module.gp);
            // Resident modules may keep argv pointers (NETCNF keeps its icon paths): keep the
            // block allocated unless the module did not stay resident.
            if (args && !(startResult == 0u || startResult == 2u))
                freeAllocation(args);
            module.resident = startResult == 0u || startResult == 2u;
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            // The address normally points into IOP RAM (sceSifAllocIopHeap + sceSifSetDma);
            // keep the EE-guest read as a fallback for callers that pass an EE buffer.
            if (!IopModuleLoader::readElfFromIopMemory(memory, guestAddress, image) &&
                !IopModuleLoader::readElfFromGuest(host, guestAddress, image))
            {
                std::ostringstream out;
                out << "[IOP] no valid IRX image at 0x" << std::hex << guestAddress;
                log(LogLevel::Warning, out.str());
                return {true, -1, -1};
            }
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            modules.erase(it);
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        IopHost &host;
        IopMemory memory;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        IopRpcBridge rpc;
        uint32_t eeCommandScratch = 0u;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::map<int, uint64_t> pendingDmaInterrupts;
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        uint64_t totalCycles = 0;
        uint64_t lastSpu2Service = 0;
        uint64_t iopTargetCycles = 0;                                  // where EE time says the IOP should be
        static constexpr uint64_t kMaxIopLeadCycles = 36864000u / 10u; // 100 ms
        uint64_t totalInstructions = 0;
        uint64_t eeCycleCarry = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        static constexpr uint64_t kDev9IrqRetryCycles = 4096u;
        std::optional<uint64_t> dev9IrqDue;
        uint64_t dev9LastDispatch = 0u;
        bool servicingDev9 = false;
        std::map<uint32_t, std::string> traceReturns; // PS2X_IOP_IMPORT_TRACE: ra -> guest import
        struct Alarm
        {
            uint32_t handler = 0;
            uint32_t argument = 0;
            uint32_t gp = 0;
        };
        std::multimap<uint64_t, Alarm> alarms; // due cycle -> THBASE alarm
        bool servicingAlarms = false;
        uint32_t callDepth = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        return m_impl->stopModule(moduleId, result);
    }

    void IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        // The EE charges a few cycles per dispatched block; running the IOP scheduler (thread
        // scan, timers, DMA, SPU2) for each single IOP cycle cost ~20% of the host time.
        // Batch into slices of kIopSliceCycles (~27 us of IOP time: far below anything the
        // EE<->IOP protocols can observe). The per-slice service calls still showed up in game
        // profiles at 256 (~130k slices/s); PS2X_IOP_SLICE overrides it for A/B tests.
        static const uint64_t kIopSliceCycles = []
        {
            const char *env = std::getenv("PS2X_IOP_SLICE");
            const unsigned long long value = env ? std::strtoull(env, nullptr, 10) : 0ull;
            return value >= 16ull && value <= 65536ull ? static_cast<uint64_t>(value) : uint64_t{1024u};
        }();
        ++g_iopStatEeCalls;
        const uint64_t total = m_impl->eeCycleCarry + eeCycles;
        if (total < kIopSliceCycles * 8u)
        {
            m_impl->eeCycleCarry = total;
            return;
        }
        const uint64_t iopCycles = total / 8u;
        m_impl->eeCycleCarry = total % 8u;
        ++g_iopStatRunCalls;
        const uint64_t runStart = ps2xStatTicks();
        m_impl->runCycles(iopCycles);
        g_iopStatRunTicks += ps2xStatTicks() - runStart;
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer);
    }

    std::string IopEmulator::describeThreads() const
    {
        return m_impl->kernel.describeThreads();
    }

    bool IopEmulator::deliverEeCommand(uint32_t commandId, const void *packet, size_t packetSize)
    {
        // One reusable 128-byte IOP buffer holds the packet while the IRX handler runs
        // (SIF command packets are at most 112 bytes).
        if (m_impl->eeCommandScratch == 0u)
            m_impl->eeCommandScratch = m_impl->memory.allocate(128u, 16u);
        return m_impl->rpc.deliverEeCommand(commandId,
                                            static_cast<const uint8_t *>(packet),
                                            packetSize,
                                            m_impl->eeCommandScratch,
                                            *m_impl);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->memory.allocate(size, alignment);
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

}
