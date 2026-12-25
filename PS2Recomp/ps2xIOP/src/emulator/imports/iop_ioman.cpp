#include "iop_ioman.h"

#include "ps2x/iop/iop_host.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <system_error>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr int32_t kENOENT = -2;
        constexpr int32_t kEBADF = -9;
        constexpr int32_t kEEXIST = -17;
        constexpr int32_t kENODEV = -19;
        constexpr int32_t kEINVAL = -22;
        constexpr int32_t kEMFILE = -24;

        // ioman open flags
        constexpr uint32_t kRead = 0x0001u;
        constexpr uint32_t kWrite = 0x0002u;
        constexpr uint32_t kAppend = 0x0100u;
        constexpr uint32_t kCreate = 0x0200u;
        constexpr uint32_t kTruncate = 0x0400u;
        constexpr uint32_t kExclusive = 0x0800u;

        // Device operation table indices (iop_device_ops_t).
        constexpr uint32_t kOpOpen = 3, kOpClose = 4, kOpRead = 5, kOpWrite = 6, kOpLseek = 7, kOpIoctl = 8,
                           kOpRemove = 9, kOpMkdir = 10, kOpRmdir = 11, kOpDopen = 12, kOpDclose = 13,
                           kOpDread = 14, kOpGetstat = 15, kOpChstat = 16, kOpDevctl = 23;

        bool logEnabled()
        {
            static const bool on = []
            {
                const char *value = std::getenv("PS2X_IOP_IOMAN_LOG");
                return value && *value && *value != '0';
            }();
            return on;
        }
    }

    IopIoman::IopIoman(IopHost &host, IopMemory &memory) noexcept
        : m_host(host), m_memory(memory)
    {
    }

    void IopIoman::reset()
    {
        for (auto &[fd, file] : m_files)
            if (file.file)
                std::fclose(file.file);
        m_files.clear();
        m_devices.clear();
        m_nextFd = 3;
    }

    bool IopIoman::parsePath(const std::string &full, ParsedPath &out)
    {
        const size_t colon = full.find(':');
        if (colon == std::string::npos || colon == 0)
            return false;
        std::string device = full.substr(0, colon);
        size_t digits = device.size();
        while (digits > 0 && std::isdigit(static_cast<unsigned char>(device[digits - 1])))
            --digits;
        out.unit = digits < device.size() ? std::atoi(device.c_str() + digits) : 0;
        device.resize(digits);
        for (char &c : device)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        out.device = device;
        out.path = full.substr(colon + 1);
        return true;
    }

    int IopIoman::findGuestDevice(const std::string &name) const
    {
        // The memory card, CD and host devices are served from host files: the real MCMAN/CDVD
        // drivers registered by the game talk to hardware (SIO2...) that is emulated at a higher
        // level (the EE-side memory card HLE uses the same mc0 folder).
        if (name == "mc" || name == "cdrom" || name == "host")
            return -1;
        for (size_t i = 0; i < m_devices.size(); ++i)
        {
            std::string lower = m_devices[i].name;
            for (char &c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower == name)
                return static_cast<int>(i);
        }
        return -1;
    }

    std::string IopIoman::hostPathFor(const std::string &full) const
    {
        ParsedPath parsed;
        if (!parsePath(full, parsed))
            return {};
        // Only the first memory card slot exists.
        if (parsed.device == "mc" && parsed.unit != 0)
            return {};
        if (parsed.device != "mc" && parsed.device != "cdrom" && parsed.device != "host")
            return {};
        return m_host.translateGuestPath(full);
    }

    int32_t IopIoman::callDeviceOp(IopGuestExecutor &executor, size_t device, uint32_t index,
                                   uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
    {
        const Device &d = m_devices[device];
        const uint32_t ops = m_memory.read32(d.address + 16u);
        const uint32_t function = ops ? m_memory.read32(ops + index * 4u) : 0u;
        if (function == 0u)
            return kEINVAL;
        return static_cast<int32_t>(executor.executeGuestFunction(function, a0, a1, a2, a3, d.gp));
    }

    uint32_t IopIoman::allocateFileStruct(int unit, size_t device)
    {
        // iop_file_t: mode, unit, device, privdata (+ room for iomanX extensions).
        const uint32_t address = m_memory.allocate(32u, 16u);
        if (address == 0u)
            return 0u;
        (void)m_memory.zeroRam(address, 32u);
        m_memory.write32(address + 4u, static_cast<uint32_t>(unit));
        m_memory.write32(address + 8u, m_devices[device].address);
        return address;
    }

    void IopIoman::writeStat(uint32_t address, const std::string &hostPath, bool directory)
    {
        // iox_stat_t: mode, attr, size, ctime[8], atime[8], mtime[8], hisize, private[6].
        (void)m_memory.zeroRam(address, 64u);
        std::error_code ec;
        uint64_t size = 0;
        if (!directory)
            size = std::filesystem::file_size(hostPath, ec);
        const uint32_t mode = (directory ? 0x1000u : 0x2000u) | 0x1FFu;
        const uint32_t attr = directory ? 0x8427u : 0x8417u; // memory card style attributes
        m_memory.write32(address + 0u, mode);
        m_memory.write32(address + 4u, attr);
        m_memory.write32(address + 8u, static_cast<uint32_t>(size));
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &now);
#else
        localtime_r(&now, &tm);
#endif
        for (uint32_t t = 0; t < 3; ++t)
        {
            const uint32_t base = address + 12u + t * 8u;
            m_memory.write8(base + 1u, static_cast<uint8_t>(tm.tm_sec));
            m_memory.write8(base + 2u, static_cast<uint8_t>(tm.tm_min));
            m_memory.write8(base + 3u, static_cast<uint8_t>(tm.tm_hour));
            m_memory.write8(base + 4u, static_cast<uint8_t>(tm.tm_mday));
            m_memory.write8(base + 5u, static_cast<uint8_t>(tm.tm_mon + 1));
            m_memory.write16(base + 6u, static_cast<uint16_t>(tm.tm_year + 1900));
        }
        m_memory.write32(address + 36u, static_cast<uint32_t>(size >> 32u));
    }

    int32_t IopIoman::open(IopGuestExecutor &executor, const std::string &full, uint32_t flags, uint32_t mode)
    {
        if (m_files.size() >= 64u)
            return kEMFILE;
        ParsedPath parsed;
        if (!parsePath(full, parsed))
            return kENODEV;

        if (const int device = findGuestDevice(parsed.device); device >= 0)
        {
            const uint32_t fileStruct = allocateFileStruct(parsed.unit, static_cast<size_t>(device));
            const uint32_t nameAddress = m_memory.allocate(static_cast<uint32_t>(parsed.path.size() + 1u), 4u);
            if (fileStruct == 0u || nameAddress == 0u)
                return kEMFILE;
            m_memory.write32(fileStruct, flags);
            (void)m_memory.writeRam(nameAddress, parsed.path.c_str(), parsed.path.size() + 1u);
            const int32_t result = callDeviceOp(executor, static_cast<size_t>(device), kOpOpen, fileStruct, nameAddress, flags, mode);
            (void)m_memory.freeAllocation(nameAddress);
            if (result < 0)
            {
                (void)m_memory.freeAllocation(fileStruct);
                return result;
            }
            OpenFile file;
            file.guest = true;
            file.device = static_cast<size_t>(device);
            file.fileStruct = fileStruct;
            const int fd = m_nextFd++;
            m_files[fd] = std::move(file);
            return fd;
        }

        const std::string hostPath = hostPathFor(full);
        if (hostPath.empty())
            return kENODEV;
        std::error_code ec;
        const bool exists = std::filesystem::exists(hostPath, ec);
        if (exists && (flags & kCreate) && (flags & kExclusive))
            return kEEXIST;
        if (!exists && !(flags & kCreate))
            return kENOENT;
        if (exists && std::filesystem::is_directory(hostPath, ec))
            return kEINVAL;
        const char *fopenMode = "rb";
        if (flags & kWrite)
        {
            if (!exists || (flags & kTruncate))
                fopenMode = (flags & kRead) ? "w+b" : "wb";
            else if (flags & kAppend)
                fopenMode = (flags & kRead) ? "a+b" : "ab";
            else
                fopenMode = "r+b";
        }
        std::FILE *fp = std::fopen(hostPath.c_str(), fopenMode);
        if (!fp)
            return kENOENT;
        OpenFile file;
        file.file = fp;
        file.hostPath = hostPath;
        const int fd = m_nextFd++;
        m_files[fd] = std::move(file);
        return fd;
    }

    bool IopIoman::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        constexpr size_t kMaxDevices = 16u;
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const uint32_t a2 = cpu.gpr[6];
        const uint32_t a3 = cpu.gpr[7];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        const auto setResult = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };
        const auto findFile = [&](uint32_t fd) -> OpenFile *
        {
            const auto it = m_files.find(static_cast<int>(fd));
            return it == m_files.end() ? nullptr : &it->second;
        };
        const auto trace = [&](const char *op, const std::string &what, int32_t result)
        {
            if (logEnabled())
                std::fprintf(stderr, "[IOP ioman] %s %s -> %d\n", op, what.c_str(), result);
        };

        switch (ordinal)
        {
        case 4: // open(name, flags, mode)
        {
            const std::string name = m_memory.readString(a0, 256u);
            const int32_t result = open(executor, name, a1, a2);
            char flagText[32];
            std::snprintf(flagText, sizeof(flagText), " (flags 0x%x)", a1);
            trace("open", name + flagText, result);
            setResult(result);
            return true;
        }
        case 5: // close(fd)
        {
            OpenFile *file = findFile(a0);
            if (!file)
            {
                setResult(kEBADF);
                return true;
            }
            int32_t result = 0;
            if (file->guest)
            {
                result = callDeviceOp(executor, file->device, file->directory ? kOpDclose : kOpClose, file->fileStruct);
                (void)m_memory.freeAllocation(file->fileStruct);
            }
            else if (file->file)
                std::fclose(file->file);
            m_files.erase(static_cast<int>(a0));
            setResult(result);
            return true;
        }
        case 6: // read(fd, buf, size)
        case 7: // write(fd, buf, size)
        {
            OpenFile *file = findFile(a0);
            if (!file || file->directory)
            {
                setResult(kEBADF);
                return true;
            }
            if (file->guest)
            {
                setResult(callDeviceOp(executor, file->device, ordinal == 6 ? kOpRead : kOpWrite, file->fileStruct, a1, a2));
                return true;
            }
            std::vector<uint8_t> buffer(a2);
            size_t done = 0;
            if (ordinal == 6)
            {
                done = std::fread(buffer.data(), 1, buffer.size(), file->file);
                (void)m_memory.writeRam(a1, buffer.data(), done);
            }
            else
            {
                if (!m_memory.readRam(a1, buffer.data(), buffer.size()))
                {
                    setResult(kEINVAL);
                    return true;
                }
                done = std::fwrite(buffer.data(), 1, buffer.size(), file->file);
                std::fflush(file->file);
            }
            setResult(static_cast<int32_t>(done));
            return true;
        }
        case 8: // lseek(fd, offset, whence)
        {
            OpenFile *file = findFile(a0);
            if (!file || file->directory)
            {
                setResult(kEBADF);
                return true;
            }
            if (file->guest)
            {
                setResult(callDeviceOp(executor, file->device, kOpLseek, file->fileStruct, a1, a2));
                return true;
            }
            const int origin = a2 == 1 ? SEEK_CUR : (a2 == 2 ? SEEK_END : SEEK_SET);
            if (std::fseek(file->file, static_cast<long>(static_cast<int32_t>(a1)), origin) != 0)
            {
                setResult(kEINVAL);
                return true;
            }
            setResult(static_cast<int32_t>(std::ftell(file->file)));
            return true;
        }
        case 9: // ioctl(fd, cmd, arg)
        {
            OpenFile *file = findFile(a0);
            if (file && file->guest)
                setResult(callDeviceOp(executor, file->device, kOpIoctl, file->fileStruct, a1, a2));
            else
                setResult(file ? 0 : kEBADF);
            return true;
        }
        case 10: // remove(name)
        case 11: // mkdir(name)
        case 12: // rmdir(name)
        {
            const std::string name = m_memory.readString(a0, 256u);
            ParsedPath parsed;
            int32_t result = kENODEV;
            if (parsePath(name, parsed))
            {
                if (const int device = findGuestDevice(parsed.device); device >= 0)
                {
                    const uint32_t fileStruct = allocateFileStruct(parsed.unit, static_cast<size_t>(device));
                    const uint32_t nameAddress = m_memory.allocate(static_cast<uint32_t>(parsed.path.size() + 1u), 4u);
                    if (fileStruct && nameAddress)
                    {
                        (void)m_memory.writeRam(nameAddress, parsed.path.c_str(), parsed.path.size() + 1u);
                        const uint32_t op = ordinal == 10 ? kOpRemove : (ordinal == 11 ? kOpMkdir : kOpRmdir);
                        result = callDeviceOp(executor, static_cast<size_t>(device), op, fileStruct, nameAddress, a1);
                    }
                    (void)m_memory.freeAllocation(nameAddress);
                    (void)m_memory.freeAllocation(fileStruct);
                }
                else if (const std::string hostPath = hostPathFor(name); !hostPath.empty())
                {
                    std::error_code ec;
                    if (ordinal == 11)
                        result = std::filesystem::exists(hostPath, ec) ? kEEXIST
                                 : (std::filesystem::create_directories(hostPath, ec) ? 0 : kENOENT);
                    else
                        result = std::filesystem::remove(hostPath, ec) ? 0 : kENOENT;
                }
            }
            trace(ordinal == 10 ? "remove" : (ordinal == 11 ? "mkdir" : "rmdir"), name, result);
            setResult(result);
            return true;
        }
        case 13: // dopen(name)
        {
            const std::string name = m_memory.readString(a0, 256u);
            ParsedPath parsed;
            int32_t result = kENODEV;
            if (parsePath(name, parsed))
            {
                if (const int device = findGuestDevice(parsed.device); device >= 0)
                {
                    const uint32_t fileStruct = allocateFileStruct(parsed.unit, static_cast<size_t>(device));
                    const uint32_t nameAddress = m_memory.allocate(static_cast<uint32_t>(parsed.path.size() + 1u), 4u);
                    if (fileStruct && nameAddress)
                    {
                        (void)m_memory.writeRam(nameAddress, parsed.path.c_str(), parsed.path.size() + 1u);
                        result = callDeviceOp(executor, static_cast<size_t>(device), kOpDopen, fileStruct, nameAddress);
                    }
                    (void)m_memory.freeAllocation(nameAddress);
                    if (result >= 0)
                    {
                        OpenFile file;
                        file.guest = true;
                        file.directory = true;
                        file.device = static_cast<size_t>(device);
                        file.fileStruct = fileStruct;
                        result = m_nextFd++;
                        m_files[result] = std::move(file);
                    }
                    else
                        (void)m_memory.freeAllocation(fileStruct);
                }
                else if (const std::string hostPath = hostPathFor(name); !hostPath.empty())
                {
                    std::error_code ec;
                    if (!std::filesystem::is_directory(hostPath, ec))
                        result = kENOENT;
                    else
                    {
                        OpenFile file;
                        file.directory = true;
                        file.hostPath = hostPath;
                        for (const auto &entry : std::filesystem::directory_iterator(hostPath, ec))
                            file.entries.push_back(entry.path().filename().string());
                        result = m_nextFd++;
                        m_files[result] = std::move(file);
                    }
                }
            }
            trace("dopen", name, result);
            setResult(result);
            return true;
        }
        case 14: // dclose(fd)
        {
            OpenFile *file = findFile(a0);
            if (!file)
            {
                setResult(kEBADF);
                return true;
            }
            int32_t result = 0;
            if (file->guest)
            {
                result = callDeviceOp(executor, file->device, kOpDclose, file->fileStruct);
                (void)m_memory.freeAllocation(file->fileStruct);
            }
            m_files.erase(static_cast<int>(a0));
            setResult(result);
            return true;
        }
        case 15: // dread(fd, iox_dirent_t *)
        {
            OpenFile *file = findFile(a0);
            if (!file || !file->directory)
            {
                setResult(kEBADF);
                return true;
            }
            if (file->guest)
            {
                setResult(callDeviceOp(executor, file->device, kOpDread, file->fileStruct, a1));
                return true;
            }
            if (file->nextEntry >= file->entries.size())
            {
                setResult(0);
                return true;
            }
            const std::string entryName = file->entries[file->nextEntry++];
            const std::string entryPath = (std::filesystem::path(file->hostPath) / entryName).string();
            std::error_code ec;
            writeStat(a1, entryPath, std::filesystem::is_directory(entryPath, ec));
            (void)m_memory.zeroRam(a1 + 64u, 256u);
            (void)m_memory.writeRam(a1 + 64u, entryName.c_str(), std::min<size_t>(entryName.size(), 255u) + 1u);
            setResult(1);
            return true;
        }
        case 16: // getstat(name, iox_stat_t *)
        case 17: // chstat(name, stat, mask)
        {
            const std::string name = m_memory.readString(a0, 256u);
            ParsedPath parsed;
            int32_t result = kENODEV;
            if (parsePath(name, parsed))
            {
                if (const int device = findGuestDevice(parsed.device); device >= 0)
                {
                    const uint32_t fileStruct = allocateFileStruct(parsed.unit, static_cast<size_t>(device));
                    const uint32_t nameAddress = m_memory.allocate(static_cast<uint32_t>(parsed.path.size() + 1u), 4u);
                    if (fileStruct && nameAddress)
                    {
                        (void)m_memory.writeRam(nameAddress, parsed.path.c_str(), parsed.path.size() + 1u);
                        result = callDeviceOp(executor, static_cast<size_t>(device), ordinal == 16 ? kOpGetstat : kOpChstat,
                                              fileStruct, nameAddress, a1, a2);
                    }
                    (void)m_memory.freeAllocation(nameAddress);
                    (void)m_memory.freeAllocation(fileStruct);
                }
                else if (const std::string hostPath = hostPathFor(name); !hostPath.empty())
                {
                    std::error_code ec;
                    if (!std::filesystem::exists(hostPath, ec))
                        result = kENOENT;
                    else
                    {
                        if (ordinal == 16)
                            writeStat(a1, hostPath, std::filesystem::is_directory(hostPath, ec));
                        result = 0;
                    }
                }
            }
            trace(ordinal == 16 ? "getstat" : "chstat", name, result);
            setResult(result);
            return true;
        }
        case 18: // format
            setResult(0);
            return true;
        case 25: // rename(old, new)
        {
            const std::string from = m_memory.readString(a0, 256u);
            const std::string to = m_memory.readString(a1, 256u);
            const std::string hostFrom = hostPathFor(from);
            std::string hostTo = hostPathFor(to);
            if (hostTo.empty() && !hostFrom.empty() && to.find(':') == std::string::npos)
                hostTo = (std::filesystem::path(hostFrom).parent_path() / to).string();
            int32_t result = kENODEV;
            if (!hostFrom.empty() && !hostTo.empty())
            {
                std::error_code ec;
                std::filesystem::rename(hostFrom, hostTo, ec);
                result = ec ? kENOENT : 0;
            }
            trace("rename", from + " -> " + to, result);
            setResult(result);
            return true;
        }
        case 26: // chdir
        case 27: // sync
        case 28: // mount
        case 29: // umount
            setResult(0);
            return true;
        case 31: // devctl(name, cmd, arg, arglen, buf, buflen)
        {
            const std::string name = m_memory.readString(a0, 256u);
            ParsedPath parsed;
            int32_t result = 0;
            if (parsePath(name, parsed))
            {
                if (const int device = findGuestDevice(parsed.device); device >= 0)
                {
                    const uint32_t fileStruct = allocateFileStruct(parsed.unit, static_cast<size_t>(device));
                    const uint32_t nameAddress = m_memory.allocate(static_cast<uint32_t>(parsed.path.size() + 1u), 4u);
                    if (fileStruct && nameAddress)
                    {
                        (void)m_memory.writeRam(nameAddress, parsed.path.c_str(), parsed.path.size() + 1u);
                        result = callDeviceOp(executor, static_cast<size_t>(device), kOpDevctl, fileStruct, nameAddress, a1, a2);
                    }
                    (void)m_memory.freeAllocation(nameAddress);
                    (void)m_memory.freeAllocation(fileStruct);
                }
            }
            (void)a3;
            trace("devctl", name, result);
            setResult(result);
            return true;
        }
        case 20: // AddDrv
        {
            if (a0 == 0u || m_devices.size() >= kMaxDevices)
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t nameAddress = m_memory.read32(a0);
            const uint32_t operations = m_memory.read32(a0 + 16u);
            const std::string name = m_memory.readString(nameAddress, 64u);
            if (nameAddress == 0u || operations == 0u || name.empty())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            m_devices.push_back({a0, cpu.gpr[28], name});
            const uint32_t init = m_memory.read32(operations);
            if (init != 0u)
            {
                const int32_t result = static_cast<int32_t>(
                    executor.executeGuestFunction(init, a0, 0u, 0u, 0u, cpu.gpr[28]));
                if (result < 0)
                {
                    m_devices.pop_back();
                    setV0(0xFFFFFFFFu);
                    return true;
                }
            }
            trace("AddDrv", name, 0);
            setV0(0u);
            return true;
        }
        case 21: // DelDrv
        {
            const std::string name = m_memory.readString(a0, 64u);
            const auto device = std::find_if(
                m_devices.begin(), m_devices.end(),
                [&](const Device &candidate)
                { return candidate.name == name; });
            if (device == m_devices.end())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t operations = m_memory.read32(device->address + 16u);
            const uint32_t deinit = operations != 0u ? m_memory.read32(operations + 4u) : 0u;
            if (deinit != 0u)
                (void)executor.executeGuestFunction(deinit, device->address, 0u, 0u, 0u, device->gp);
            m_devices.erase(device);
            setV0(0u);
            return true;
        }
        default:
            return false;
        }
    }
}
