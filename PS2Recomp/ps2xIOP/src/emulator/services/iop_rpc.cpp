#include "iop_rpc.h"

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace ps2x::iop::detail
{
    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept
        : m_host(host), m_memory(memory), m_kernel(kernel)
    {
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_cmdHandlers.clear();
        m_eeClients.clear();
        ++m_generation;
        std::fill(std::begin(m_sregs), std::end(m_sregs), 0u);
        m_nextDmaId = 1u;
        m_sifInitialized = false;
    }

    bool IopRpcBridge::deliverEeCommand(uint32_t commandId,
                                        const uint8_t *packet,
                                        size_t packetSize,
                                        uint32_t scratchAddress,
                                        IopGuestExecutor &executor)
    {
        constexpr uint32_t kSifCmdSetSreg = 0x80000001u;
        constexpr size_t kHeaderSize = 16u;
        constexpr size_t kMaxPacketSize = 112u;
        if (!packet || packetSize < kHeaderSize || packetSize > kMaxPacketSize)
            return false;

        if (commandId == kSifCmdSetSreg && packetSize >= kHeaderSize + 8u)
        {
            uint32_t reg = 0;
            uint32_t value = 0;
            std::memcpy(&reg, packet + kHeaderSize, sizeof(reg));
            std::memcpy(&value, packet + kHeaderSize + 4u, sizeof(value));
            m_sregs[reg & 31u] = value;
            return true;
        }

        const auto it = m_cmdHandlers.find(commandId);
        if (it == m_cmdHandlers.end() || it->second.function == 0u || scratchAddress == 0u)
            return false;
        if (!m_memory.writeRam(scratchAddress, packet, packetSize))
            return false;
        (void)executor.executeGuestFunction(it->second.function, scratchAddress, it->second.data, 0u, 0u, it->second.gp);
        return true;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 7: // sceSifSetDma
        {
            constexpr uint32_t kDescriptorSize = 16u;
            constexpr uint32_t kMaxDescriptors = 32u;
            const uint32_t descriptorAddress = cpu.gpr[4];
            const uint32_t descriptorCount = cpu.gpr[5];
            if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            {
                setV0(0u);
                return true;
            }

            struct PendingTransfer
            {
                uint32_t source = 0u;
                uint32_t destination = 0u;
                uint32_t size = 0u;
            };

            std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
            const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
            if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            {
                setV0(0u);
                return true;
            }

            std::array<PendingTransfer, kMaxDescriptors> pending{};
            uint32_t pendingCount = 0u;
            uint32_t largestTransfer = 0u;
            for (uint32_t i = 0u; i < descriptorCount; ++i)
            {
                const uint32_t source = descriptorWords[i * 4u + 0u];
                const uint32_t destination = descriptorWords[i * 4u + 1u];
                const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
                if (signedSize <= 0)
                    continue;

                const uint32_t size = static_cast<uint32_t>(signedSize);
                if (!m_memory.ownsRamRange(source, size))
                {
                    setV0(0u);
                    return true;
                }
                pending[pendingCount++] = {source, destination, size};
                largestTransfer = std::max(largestTransfer, size);
            }

            // IOP-side sceSifSetDma sends IOP RAM to the EE. Validate all EE
            // destinations before committing any write so a bad chain cannot
            // partially update guest memory, but maybe we could skip this check if we trust the EE-side SIF driver to validate the chain ?!
            // TODO check later
            std::vector<uint8_t> scratch(largestTransfer);
            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_host.readGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) || !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            {
                m_nextDmaId = 1u;
            }
            setV0(dmaId);
            return true;
        }
        case 8: // sceSifDmaStat
            setV0(0xFFFFFFFFu);
            return true;
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        default:
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::bindEeRpc(IopCpuState &cpu)
    {
        // SifRpcClientData_t: hdr {pkt_addr, rpc_id, sema_id, mode} 0x00, command 0x10, buff 0x14,
        // cbuff 0x18, end_function 0x1C, end_param 0x20, server 0x24.
        const uint32_t client = cpu.gpr[4];
        const uint32_t sid = cpu.gpr[5];
        EeRpcServerInfo server{};
        if (client == 0u || !m_memory.ownsRamRange(client, 0x28u) || !m_host.findEeRpcServer(sid, server))
            return false;

        m_memory.write32(client + 0x0Cu, cpu.gpr[6]);
        m_memory.write32(client + 0x10u, 0u);
        m_memory.write32(client + 0x14u, server.buffer);
        m_memory.write32(client + 0x18u, server.clientBuffer);
        m_memory.write32(client + 0x1Cu, 0u);
        m_memory.write32(client + 0x20u, 0u);
        m_memory.write32(client + 0x24u, server.serverData);
        m_eeClients[client] = sid;

        static uint32_t s_bindLogs = 0;
        if (s_bindLogs < 16u)
        {
            ++s_bindLogs;
            std::fprintf(stderr, "[IOP->EE rpc] bind client=0x%x sid=0x%x server=0x%x func=0x%x buff=0x%x\n",
                         client, sid, server.serverData, server.function, server.buffer);
        }
        return true;
    }

    bool IopRpcBridge::callEeRpc(IopCpuState &cpu, IopGuestExecutor &executor)
    {
        const uint32_t client = cpu.gpr[4];
        const auto bound = m_eeClients.find(client);
        if (bound == m_eeClients.end())
            return false;

        const uint32_t sid = bound->second;
        const uint32_t function = cpu.gpr[5];
        const uint32_t mode = cpu.gpr[6];
        const uint32_t send = cpu.gpr[7];
        const uint32_t stackPointer = cpu.gpr[29];
        const uint32_t sendSize = m_memory.read32(stackPointer + 16u);
        const uint32_t receive = m_memory.read32(stackPointer + 20u);
        const uint32_t receiveSize = m_memory.read32(stackPointer + 24u);
        const uint32_t endFunction = m_memory.read32(stackPointer + 28u);
        const uint32_t endParameter = m_memory.read32(stackPointer + 32u);
        const uint32_t gp = cpu.gpr[28];

        m_memory.write32(client + 0x0Cu, mode);
        m_memory.write32(client + 0x10u, function);
        m_memory.write32(client + 0x1Cu, endFunction);
        m_memory.write32(client + 0x20u, endParameter);

        std::vector<uint8_t> payload;
        if (send != 0u && sendSize != 0u && m_memory.ownsRamRange(send, sendSize))
        {
            payload.resize(sendSize);
            (void)m_memory.readRam(send, payload.data(), payload.size());
        }

        // Blocking mode: the caller sleeps until the EE server has run and the reply is copied.
        // The IOP runs inline on the EE executor thread (EeScheduler::accountCycles), and the EE
        // invocation's completion runs there too, outside any IOP slice.
        const bool blocking = (mode & 1u) == 0u;
        const int waiter = blocking ? m_kernel.blockCurrentOnRpc(cpu) : 0;
        const uint32_t generation = m_generation;
        IopGuestExecutor *const callbackExecutor = &executor;
        auto complete = [this, generation, sid, function, sendSize, receive, receiveSize, endFunction, endParameter, gp, waiter,
                         callbackExecutor](uint32_t result)
        {
            if (generation != m_generation)
                return;
            if (receive != 0u && receiveSize != 0u && result != 0u && m_memory.ownsRamRange(receive, receiveSize))
            {
                std::vector<uint8_t> reply(receiveSize);
                if (m_host.readGuest(result, reply.data(), reply.size()))
                    (void)m_memory.writeRam(receive, reply.data(), reply.size());
            }

            static uint32_t s_callLogs = 0;
            if (s_callLogs < 32u)
            {
                ++s_callLogs;
                std::fprintf(stderr, "[IOP->EE rpc] sid=0x%x fno=0x%x ssize=%u rsize=%u -> v0=0x%x\n",
                             sid, function, sendSize, receiveSize, result);
            }

            // Like the SIF RPC end handler: end_function (both modes), then wake a blocked caller.
            if (endFunction != 0u)
                (void)callbackExecutor->executeGuestFunction(endFunction, endParameter, 0u, 0u, 0u, gp);
            if (waiter != 0)
                m_kernel.resumeRpcWaiter(waiter);
        };

        if (!m_host.callEeRpcServer(sid, function, payload.empty() ? nullptr : payload.data(), payload.size(), std::move(complete)))
        {
            static uint32_t s_failLogs = 0;
            if (s_failLogs < 8u)
            {
                ++s_failLogs;
                std::fprintf(stderr, "[IOP->EE rpc] sid=0x%x fno=0x%x: EE server unavailable\n", sid, function);
            }
            if (waiter != 0)
                m_kernel.resumeRpcWaiter(waiter);
        }
        return true;
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        if (ordinal == 7 || ordinal == 10 || ordinal == 11)
        {
            static uint32_t s_sifCmdLogs = 0;
            if (s_sifCmdLogs < 64u)
            {
                ++s_sifCmdLogs;
                std::fprintf(stderr, "[IOP sifcmd] ordinal=%u a0=0x%x a1=0x%x a2=0x%x ra=0x%x\n",
                             static_cast<unsigned>(ordinal), cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], cpu.gpr[31]);
            }
        }
        switch (ordinal)
        {
        case 6: // sceSifGetSreg(reg)
            setV0(m_sregs[cpu.gpr[4] & 31u]);
            return true;
        case 7: // sceSifSetSreg(reg, value) -> previous value
        {
            const uint32_t reg = cpu.gpr[4] & 31u;
            const uint32_t previous = m_sregs[reg];
            m_sregs[reg] = cpu.gpr[5];
            setV0(previous);
            return true;
        }
        case 10: // sceSifAddCmdHandler(cid, handler, data)
            m_cmdHandlers[cpu.gpr[4]] = CmdHandler{cpu.gpr[5], cpu.gpr[6], cpu.gpr[28]};
            setV0(0);
            return true;
        case 11: // sceSifRemoveCmdHandler(cid)
            m_cmdHandlers.erase(cpu.gpr[4]);
            setV0(0);
            return true;
        case 4: // InitCmd
        case 5:
        case 8:
        case 9:
        case 14: // InitRpc
            setV0(0);
            return true;
        case 15: // sceSifBindRpc(client, sid, mode): EE-registered servers bind, others keep retrying
            (void)bindEeRpc(cpu);
            setV0(0);
            return true;
        case 16: // sceSifCallRpc(client, fno, mode, send, ssize, receive, rsize, end_function, end_param)
            (void)callEeRpc(cpu, executor);
            setV0(0);
            return true;
        case 12: // sceSifSendCmd
        case 13: // isceSifSendCmd
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !m_memory.ownsRamRange(packetAddress, packetSize))
            {
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                if (extraSource == 0u || extraDestination == 0u ||
                    !m_memory.ownsRamRange(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            m_servers[server.sid] = server;
            if (server.serverData != 0u)
            {
                m_memory.write32(server.serverData + 0x20u, server.sid);
                m_memory.write32(server.serverData + 0x28u, server.function);
                m_memory.write32(server.serverData + 0x2Cu, server.buffer);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            setV0(cpu.gpr[4]);
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
            m_kernel.sleepCurrent(cpu);
            setV0(0);
            return true;
        case 23:
            setV0(0);
            return true;
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
        case 28:
        case 29:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        RpcResult result{};
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        RpcServer &server = serverIt->second;
        if (request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        // PS2X_IOP_RPC_LOG=n: log the first n calls (default 32) with their first send/reply words.
        static const uint32_t s_rpcLogLimit = []
        {
            const char *value = std::getenv("PS2X_IOP_RPC_LOG");
            return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 32u;
        }();
        static uint32_t s_rpcLogs = 0;
        const bool logCall = s_rpcLogs < s_rpcLogLimit;
        uint32_t sendWords[4] = {};
        if (logCall)
        {
            ++s_rpcLogs;
            (void)m_memory.readRam(server.buffer, sendWords, sizeof(sendWords));
        }
        uint32_t returnPointer = executor.executeGuestFunction(server.function,
                                                               request.function,
                                                               server.buffer,
                                                               request.send.size,
                                                               0u,
                                                               server.gp);
        if (returnPointer == 0u)
            returnPointer = server.buffer;
        if (logCall)
        {
            uint32_t replyWords[4] = {};
            (void)m_memory.readRam(returnPointer, replyWords, sizeof(replyWords));
            std::fprintf(stderr, "[IOP rpc] sid=0x%x fn=0x%x func=0x%x buffer=0x%x send=0x%x/0x%x [%x %x %x %x] -> 0x%x [%x %x %x %x]\n",
                         request.sid, request.function, server.function, server.buffer, request.send.address, request.send.size,
                         sendWords[0], sendWords[1], sendWords[2], sendWords[3], returnPointer,
                         replyWords[0], replyWords[1], replyWords[2], replyWords[3]);
        }
        if (request.receive.address != 0u && request.receive.size != 0u && returnPointer != 0u)
        {
            const uint32_t physical = IopMemory::physicalAddress(returnPointer);
            if (physical < IopMemory::RamSize)
            {
                const uint32_t copySize = std::min<uint32_t>(request.receive.size, IopMemory::RamSize - physical);
                (void)m_host.writeGuest(request.receive.address, m_memory.ram().data() + physical, copySize);
                if (copySize < request.receive.size)
                    (void)m_host.zeroGuest(request.receive.address + copySize, request.receive.size - copySize);
            }
        }

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer)
    {
        // The EE SIF transport owns the actual directional memory movement.
        // Services still receive both phases through IopSubsystem, but mirroring
        // IOP bytes through an equal-numbered EE address would alias two distinct
        // PS2 address spaces and can overwrite live game data.
        (void)transfer;
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            const uint32_t function = IopMemory::physicalAddress(server->second.function);
            if (function >= base && function < base + size)
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.function != 0u;
    }
}
