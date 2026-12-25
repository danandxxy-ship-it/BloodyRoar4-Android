#pragma once

#include "ps2x/iop/iop_types.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopMemory;

    class IopGuestExecutor
    {
    public:
        virtual ~IopGuestExecutor() = default;

        [[nodiscard]] virtual uint32_t executeGuestFunction(uint32_t address,
                                                            uint32_t a0,
                                                            uint32_t a1,
                                                            uint32_t a2,
                                                            uint32_t a3,
                                                            uint32_t gp) = 0;
        [[nodiscard]] virtual uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                                      uint32_t a0,
                                                                      uint32_t a1,
                                                                      uint32_t a2,
                                                                      uint32_t a3,
                                                                      uint32_t gp,
                                                                      uint32_t instructionBudget)
        {
            return executeGuestFunction(address, a0, a1, a2, a3, gp);
        }
    };

    class IopRpcBridge
    {
    public:
        IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept;

        void reset();
        [[nodiscard]] bool dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor);
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request, IopGuestExecutor &executor);
        void onSifTransfer(const SifTransfer &transfer);
        void removeServersInRange(uint32_t base, uint32_t size);

        [[nodiscard]] bool hasServer(uint32_t sid) const noexcept;
        [[nodiscard]] size_t serverCount() const noexcept { return m_servers.size(); }

        // EE -> IOP SIF command (EE sceSifSendCmd). SET_SREG (0x80000001) updates the IOP
        // software registers; other commands run the handler an IRX registered with
        // sceSifAddCmdHandler, with the packet copied to scratchAddress in IOP RAM.
        [[nodiscard]] bool deliverEeCommand(uint32_t commandId,
                                            const uint8_t *packet,
                                            size_t packetSize,
                                            uint32_t scratchAddress,
                                            IopGuestExecutor &executor);

    private:
        // IOP -> EE RPC: sceSifBindRpc / sceSifCallRpc on a server the EE registered.
        [[nodiscard]] bool bindEeRpc(IopCpuState &cpu);
        [[nodiscard]] bool callEeRpc(IopCpuState &cpu, IopGuestExecutor &executor);

        struct CmdHandler
        {
            uint32_t function = 0;
            uint32_t data = 0;
            uint32_t gp = 0;
        };
        struct RpcServer
        {
            uint32_t sid = 0;
            uint32_t serverData = 0;
            uint32_t function = 0;
            uint32_t gp = 0;
            uint32_t buffer = 0;
            uint32_t callback = 0;
            uint32_t callbackBuffer = 0;
            uint32_t queue = 0;
        };

        IopHost &m_host;
        IopMemory &m_memory;
        IopKernel &m_kernel;
        std::unordered_map<uint32_t, RpcServer> m_servers;
        std::unordered_map<uint32_t, CmdHandler> m_cmdHandlers;
        std::unordered_map<uint32_t, uint32_t> m_eeClients; // IOP client data address -> EE server sid
        uint32_t m_generation = 0;                          // completions from before a reset are dropped
        uint32_t m_sregs[32]{};
        uint32_t m_nextDmaId = 1u;
        bool m_sifInitialized = false;
    };
}
