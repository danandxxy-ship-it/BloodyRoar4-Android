#pragma once

#include "iop_cpu.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopThreadState : uint8_t
    {
        Dormant,
        Ready,
        Running,
        Sleep,
        Delay,
        Semaphore,
        EventFlag,
        Suspended,
        Dead,
        MessageBox,
        RpcWait, // blocking sceSifCallRpc to an EE server, until its reply arrives
    };

    struct IopThread
    {
        int id = 0;
        IopThreadState state = IopThreadState::Dormant;
        IopCpuState cpu;
        uint32_t entry = 0;
        uint32_t stackBase = 0;
        uint32_t stackSize = 0;
        uint32_t priority = 0x40;
        uint32_t initialPriority = 0x40;
        uint32_t option = 0;
        uint32_t attr = 0;
        uint64_t wakeCycle = 0;
        int waitId = 0;
        uint32_t waitBits = 0;
        uint32_t waitMode = 0;
        uint32_t waitResultAddress = 0;
        int wakeupCount = 0;
    };

    class IopKernel
    {
    public:
        explicit IopKernel(IopMemory &memory) noexcept;

        void reset();

        [[nodiscard]] bool dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);
        [[nodiscard]] bool dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchEventImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchMessageBoxImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchVplImport(uint16_t ordinal, IopCpuState &cpu);

        [[nodiscard]] int createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits);
        [[nodiscard]] bool setInternalEventFlag(int id, uint32_t bits);

        void sleepCurrent(IopCpuState &cpu);
        void delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu);
        // Blocks the thread running on cpu until resumeRpcWaiter(id); 0 when cpu is not a thread's.
        [[nodiscard]] int blockCurrentOnRpc(IopCpuState &cpu);
        void resumeRpcWaiter(int id);

        [[nodiscard]] IopThread *beginNextReady(uint64_t currentCycle);
        [[nodiscard]] const IopThread *currentThread() const { return m_currentThread; }
        [[nodiscard]] uint64_t nextWakeCycle(uint64_t fallback) const;
        void endTimeslice(IopThread &thread, uint32_t returnSentinel);
        void cleanupDeadThreads();
        void terminateThreadsInRange(uint32_t base, uint32_t size);

        [[nodiscard]] size_t threadCount() const noexcept { return m_threads.size(); }
        // Debug: "{id state pc ra waitId prio}" for every thread.
        [[nodiscard]] std::string describeThreads() const;

    private:
        struct Semaphore
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            int current = 0;
            int maximum = 1;
        };

        struct EventFlag
        {
            int id = 0;
            uint32_t bits = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
        };

        struct MessageBox
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            std::deque<uint32_t> messages; // guest addresses of iop_message_t
        };

        // Variable-length memory pool: one IOP allocation, first-fit inside it.
        struct VariablePool
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            uint32_t base = 0;
            uint32_t size = 0;
            std::map<uint32_t, uint32_t> freeBlocks; // address -> size
            std::map<uint32_t, uint32_t> usedBlocks; // address -> size
        };

        [[nodiscard]] static uint32_t allocateFromPool(VariablePool &pool, uint32_t size);
        [[nodiscard]] static bool freeToPool(VariablePool &pool, uint32_t address);

        [[nodiscard]] bool referThreadStatus(int id, uint32_t outputAddress);
        void wakeOneSemaphore(int id);
        [[nodiscard]] static bool eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode);
        void wakeEventWaiters(EventFlag &event);

        IopMemory &m_memory;
        std::map<int, IopThread> m_threads;
        std::map<int, Semaphore> m_semaphores;
        std::map<int, EventFlag> m_eventFlags;
        std::map<int, MessageBox> m_messageBoxes;
        std::map<int, VariablePool> m_variablePools;
        uint32_t m_nextMessageBoxId = 1;
        uint32_t m_nextVariablePoolId = 1;
        uint32_t m_nextThreadId = 1;
        uint32_t m_nextSemaphoreId = 1;
        uint32_t m_nextEventFlagId = 1;
        IopThread *m_currentThread = nullptr;
    };
}
