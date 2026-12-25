#pragma once

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopMemory;

    // IOP-side file I/O (ioman/iomanX imports of real IRX modules such as NETCNF): mc0:, cdrom0:
    // and host: map to host files through IopHost::translateGuestPath; devices registered with
    // AddDrv by guest modules are called through their operation tables.
    class IopIoman
    {
    public:
        IopIoman(IopHost &host, IopMemory &memory) noexcept;

        void reset();
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor);

    private:
        struct Device
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
            std::string name;
        };

        struct OpenFile
        {
            bool guest = false;
            // Host file / directory.
            std::FILE *file = nullptr;
            bool directory = false;
            std::vector<std::string> entries; // directory listing (names)
            std::string hostPath;
            size_t nextEntry = 0;
            // Guest device.
            size_t device = 0;
            uint32_t fileStruct = 0;
        };

        struct ParsedPath
        {
            std::string device; // without unit number, lower case
            int unit = 0;
            std::string path;   // after the colon
        };

        [[nodiscard]] static bool parsePath(const std::string &full, ParsedPath &out);
        [[nodiscard]] int findGuestDevice(const std::string &name) const;
        [[nodiscard]] std::string hostPathFor(const std::string &full) const;
        int32_t callDeviceOp(IopGuestExecutor &executor, size_t device, uint32_t index,
                             uint32_t a0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0);
        uint32_t allocateFileStruct(int unit, size_t device);
        void writeStat(uint32_t address, const std::string &hostPath, bool directory);
        int32_t open(IopGuestExecutor &executor, const std::string &full, uint32_t flags, uint32_t mode);

        IopHost &m_host;
        IopMemory &m_memory;
        std::vector<Device> m_devices;
        std::map<int, OpenFile> m_files;
        int m_nextFd = 3;
    };
}
