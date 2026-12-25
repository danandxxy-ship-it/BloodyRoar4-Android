#pragma once

#include <unordered_map>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop::detail
{
    class IopMemory;

    struct IopImportCall
    {
        std::string library;
        uint16_t ordinal = 0;
        uint16_t version = 0;
    };

    class IopImportRegistry
    {
    public:
        explicit IopImportRegistry(IopMemory &memory) noexcept;

        void reset();
        [[nodiscard]] std::optional<IopImportCall> decode(uint32_t pc) const;

        // An import stub at pc, decoded once: the IOP calls the same stubs tens of thousands of
        // times a second (the sound driver's libsd calls for every voice), and decode() scans the
        // module's import table and builds the library name each time. Checked against the stub's
        // two words and its table header on every use, so changed code is decoded again.
        struct CachedImport
        {
            uint32_t stubWord0 = 0;
            uint32_t stubWord1 = 0;
            uint32_t table = 0;
            uint32_t tableName0 = 0;
            uint32_t tableName1 = 0;
            IopImportCall call;
            uint32_t guestTarget = 0;      // set by the caller once it jumped into a guest library
            uint32_t targetGeneration = 0; // generation() when guestTarget was set
        };
        [[nodiscard]] CachedImport *decodeCached(uint32_t pc) const;
        // Changes whenever export tables are registered or released (guest targets go stale).
        [[nodiscard]] uint32_t generation() const noexcept { return m_generation; }
        [[nodiscard]] bool registerExportTable(uint32_t address);
        [[nodiscard]] bool releaseExportTable(uint32_t address);
        [[nodiscard]] uint32_t findTable(std::string_view library, std::optional<uint16_t> version = std::nullopt) const;
        [[nodiscard]] uint32_t resolve(std::string_view library, uint16_t ordinal, std::optional<uint16_t> version = std::nullopt) const;
        [[nodiscard]] int32_t setRebootTimeLibraryHandlingMode(uint32_t address, uint32_t mode);
        void eraseRange(uint32_t base, uint32_t size);

    private:
        struct ExportLibrary
        {
            uint32_t tableAddress = 0;
            uint16_t version = 0;
            std::string name;
            std::vector<uint32_t> functions;
        };

        [[nodiscard]] const ExportLibrary *findLibrary(std::string_view name, std::optional<uint16_t> version) const;
        [[nodiscard]] std::optional<IopImportCall> decodeAt(uint32_t pc, uint32_t *tableOut) const;

        IopMemory &m_memory;
        std::map<uint32_t, ExportLibrary> m_libraries;
        uint32_t m_generation = 1;
        mutable std::unordered_map<uint32_t, CachedImport> m_decoded;
    };
}
