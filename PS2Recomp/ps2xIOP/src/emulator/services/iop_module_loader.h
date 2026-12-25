#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopImageLoadError : uint8_t
    {
        None,
        InvalidElf,
        ArenaExhausted,
        MalformedImage,
    };

    struct IopImageLoadResult
    {
        IopImageLoadError error = IopImageLoadError::MalformedImage;
        uint32_t base = 0;
        uint32_t size = 0;
        uint32_t entry = 0;
        uint32_t gp = 0;
        uint32_t nextModuleCursor = 0;
        bool relocationsComplete = true;
        // From the .iopmod header (used by MODLOAD queries such as SearchModuleByName).
        std::string moduleName;
        uint16_t moduleVersion = 0;

        [[nodiscard]] explicit operator bool() const noexcept
        {
            return error == IopImageLoadError::None;
        }
    };

    class IopModuleLoader
    {
    public:
        [[nodiscard]] static bool readWholeHostFile(IopHost &host, std::string_view guestPath, std::vector<uint8_t> &bytes);
        [[nodiscard]] static bool readElfFromGuest(IopHost &host, uint32_t guestAddress, std::vector<uint8_t> &bytes);
        // sceSifLoadModuleBuffer passes an IOP address: the EE copied the IRX into IOP RAM
        // (sceSifAllocIopHeap + sceSifSetDma), so the image must be read from there.
        [[nodiscard]] static bool readElfFromIopMemory(const IopMemory &memory, uint32_t iopAddress, std::vector<uint8_t> &bytes);
        [[nodiscard]] static IopImageLoadResult load(std::span<const uint8_t> image, IopMemory &memory, uint32_t moduleCursor);

    private:
        template <typename Reader>
        [[nodiscard]] static bool readElfImage(Reader &&read, uint32_t guestAddress, std::vector<uint8_t> &bytes);
    };
}
