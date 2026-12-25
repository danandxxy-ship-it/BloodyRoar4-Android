// Based on Blackline Interactive implementation
#include "vu_worker.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_vu1.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#if defined(__ANDROID__) || defined(__linux__)
#include <pthread.h>
#include <sys/resource.h>
#endif
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/ps2_memory.h"
#include "vif1_irq_queue.h"
#include "gs/gs_dump_writer.h"
#include "vif1_source.h"
#include <algorithm>
#include "ps2x/host_intrin.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    // PS2X_CMP_MSCAL=n1,n2,...: write VU1 data memory at the n-th MSCAL/MSCALF/MSCNT (before
    // the program runs) to logs\local_vu1_<n>.bin, to diff against the GS host's copy.
    uint32_t g_vu1ProgramCount = 0;

    // PS2X_CMP_PATH1=from,to: VU1 program numbers whose PATH1 output is compared with the host.
    bool comparePath1Window()
    {
        static const std::pair<uint32_t, uint32_t> window = []
        {
            std::pair<uint32_t, uint32_t> w{0u, 0u};
            if (const char *env = std::getenv("PS2X_CMP_PATH1"))
            {
                char *end = nullptr;
                w.first = static_cast<uint32_t>(std::strtoul(env, &end, 10));
                if (end && *end == ',')
                    w.second = static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 10));
            }
            return w;
        }();
        return window.second != 0u && g_vu1ProgramCount >= window.first && g_vu1ProgramCount <= window.second;
    }

    void dumpVu1ForCompare(const uint8_t *vu1Data, uint32_t startPc, uint32_t top)
    {
        static const std::vector<uint32_t> targets = []
        {
            std::vector<uint32_t> list;
            if (const char *env = std::getenv("PS2X_CMP_MSCAL"))
            {
                for (const char *p = env; *p;)
                {
                    list.push_back(static_cast<uint32_t>(std::strtoul(p, const_cast<char **>(&p), 10)));
                    while (*p == ',')
                        ++p;
                    if (*p && (*p < '0' || *p > '9'))
                        break;
                }
            }
            return list;
        }();
        const uint32_t count = g_vu1ProgramCount;
        if (targets.empty() || !vu1Data || std::find(targets.begin(), targets.end(), count) == targets.end())
            return;
        char name[128];
        std::snprintf(name, sizeof(name), "C:\\NBAStreetRecomp\\logs\\local_vu1_%u.bin", count);
        if (FILE *f = std::fopen(name, "wb"))
        {
            std::fwrite(vu1Data, 1, PS2_VU1_DATA_SIZE, f);
            std::fclose(f);
        }
        std::fprintf(stderr, "[vu1:cmp] dumped #%u pc=0x%X top=0x%X\n", count, startPc, top);
    }

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage)
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }
}

uint32_t ps2Vu1ProgramCount()
{
    return g_vu1ProgramCount;
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

extern uint64_t g_ps2StatVif1Ticks; // ps2_runtime.cpp, frame-budget report
bool ps2Path3TraceActive();         // ps2_memory.cpp, PS2X_PATH3_TRACE
extern bool g_path3ReleaseOnePacket; // ps2_memory.cpp, flushMaskedPath3Packets
extern bool g_path3ViaVif1Direct;    // ps2_memory.cpp, flushMaskedPath3Packets

namespace
{
    void forwardVif1(const ps2_vif1_source::Contiguous &src, uint32_t begin, uint32_t end)
    {
        ps2_gsdump::vif1(src.data + begin, end - begin);
    }

    void forwardVif1(const ps2_vif1_source::Segmented &src, uint32_t begin, uint32_t end)
    {
        static thread_local std::vector<ps2_gsdump::Span> spans;
        spans.clear();
        src.spans(begin, end, [](const ps2_gsdump::Span &span) { spans.push_back(span); });
        ps2_gsdump::vif1(spans.data(), spans.size());
    }

    // Remote VU: PATH3 released by the VIF1 list goes to the host inside its VIF1 stream, as
    // DIRECT data at this command boundary, instead of as a GS transfer of its own. The host runs
    // VU1 on its MTVU thread, whose PATH1 output reaches the GS only when the program has run, so
    // a separate PATH3 transfer overtook the draws queued before it (textures replaced too early:
    // wrong stage/HUD textures in fights); its GIF unit orders DIRECT behind that output.
    // (PS2X_PATH3_VIA_DIRECT=0 sends PATH3 transfers.)
    bool path3ViaVif1Direct()
    {
        static const bool s_enabled = []
        {
            const char *env = std::getenv("PS2X_PATH3_VIA_DIRECT");
            return !(env && env[0] == '0');
        }();
        return s_enabled && !ps2xvu::active() && ps2_gsdump::remoteVu();
    }
}

#include "vu_worker.inl"

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (ps2xvu::t_task != ps2xvu::Task::None)
    {
        // vu_worker.inl's own VIF1
        if (ps2xvu::t_task == ps2xvu::Task::Attach)
        {
            m_vu1Code = ps2xvu::g_attachFrom->m_vu1Code;
            m_vu1Data = ps2xvu::g_attachFrom->m_vu1Data;
            vif1_regs = ps2xvu::g_attachFrom->vif1_regs;
        }
        else if (ps2xvu::t_task == ps2xvu::Task::Code)
        {
            markVU1CodeModified();
        }
        else
        {
            std::memset(&vif1_regs, 0, sizeof(vif1_regs));
            m_vif1PendingPath2ImageQwc = 0u;
            m_vif1PendingPath2DirectHl = false;
            m_path3Masked = false;
        }
        return;
    }
    processVIF1Source(ps2_vif1_source::Contiguous{data, sizeBytes});
}

void PS2Memory::processVIF1Segments(const ps2_gsdump::Span *spans, size_t count)
{
    processVIF1Source(ps2_vif1_source::Segmented(spans, count));
}

// The VIF1 decoder, reading from a contiguous buffer or from a DMA chain in place (vif1_source.h).
template <typename Source>
void PS2Memory::processVIF1Source(const Source &src)
{
    const uint32_t sizeBytes = src.size();
    if (sizeBytes == 0u)
        return;
    struct StatTimer
    {
        uint64_t start = ps2xStatTicks();
        ~StatTimer() { g_ps2StatVif1Ticks += ps2xStatTicks() - start; }
    } statTimer;

    uint32_t pos = 0;
    // Set after an interrupting VIFcode: VIF1 stalls once that command (and its data)
    // is done. VIF1_ERR.MII (bit 0) masks the i-bit.
    bool stallAfterCommand = false;

    // Remote VU (the live GS host runs VIF1 + VU1): the bytes this VIF consumes are forwarded
    // in stream order, and before anything else reaches the GS from here (released PATH3
    // packets) the VIF1 data preceding it is sent first. Locally only the VIF state,
    // interrupts and stalls are kept: no VU1 execution and no PATH2 output.
    const bool remoteVu = ps2_gsdump::remoteVu();
    uint32_t forwarded = 0u;
    const auto forwardUpTo = [&](uint32_t end)
    {
        end = std::min(end, sizeBytes);
        if (remoteVu && end > forwarded)
        {
            forwardVif1(src, forwarded, end);
            forwarded = end;
        }
    };

    while (pos + 4 <= sizeBytes)
    {
        if (stallAfterCommand && m_vif1PendingPath2ImageQwc == 0u)
        {
            forwardUpTo(pos);
            ps2_vif1_irq::noteStall(pos);
            return;
        }

        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, availableQw);
            if (!remoteVu) // remote VU: the host's VIF1 sends the image itself
            {
                std::vector<uint8_t> imagePacket(16u + static_cast<size_t>(chunkQw) * 16u, 0u);
                const uint64_t imageTag =
                    static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                    ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                    (static_cast<uint64_t>(kGifFmtImage) << 58);
                std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
                src.copy(imagePacket.data() + 16u, pos, chunkQw * 16u);
                submitGifPacket(GifPathId::Path2, imagePacket.data(), static_cast<uint32_t>(imagePacket.size()), true, m_vif1PendingPath2DirectHl);
            }

            pos += chunkQw * 16u;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            continue;
        }

        const uint32_t cmd = src.read32(pos);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;
        // PS2X_PATH3_TRACE: the VIFcodes inside a PATH3 window (MSKPATH3 0 ... 1)
        if (!m_path3Masked && opcode != VIF_MSKPATH3 && ps2Path3TraceActive())
            std::fprintf(stderr, "[path3]   vif %02x num=%u imm=0x%x\n", opcode, num, imm);

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq && !ps2xvu::onWorker()) // (the game's side raises the interrupt and stalls)
        {
            vif1_regs.stat |= (1u << 11); // INT
            ps2_vif1_irq::push(cmd);      // raised as INTC 5 once the DMA write returns
            if (ps2_vif1_irq::stallAllowed() && (vif1_regs.err & 1u) == 0u)
                stallAfterCommand = true;
        }

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked != m_path3Masked && ps2Path3TraceActive())
                std::fprintf(stderr, "[path3] MSKPATH3 %d at vif1 +0x%x of 0x%x\n", m_path3Masked ? 1 : 0, pos, sizeBytes);
            if (wasMasked && !m_path3Masked && !ps2xvu::onWorker())
            {
                // Inside the list the window passes one GIF packet (flushMaskedPath3Packets);
                // what is still queued when the list ends unmasked goes at its end (below).
                forwardUpTo(pos);
                g_path3ReleaseOnePacket = true;
                g_path3ViaVif1Direct = path3ViaVif1Direct();
                flushMaskedPath3Packets();
                g_path3ReleaseOnePacket = false;
                g_path3ViaVif1Direct = false;
            }
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            ++g_vu1ProgramCount;
            dumpVu1ForCompare(m_vu1Data, startPC, runTop);
            if (m_vu1MscalCallback && (!remoteVu || comparePath1Window()))
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            ++g_vu1ProgramCount;
            dumpVu1ForCompare(m_vu1Data, 0xFFFFFFFFu, runTop);
            if (m_vu1MscntCallback && (!remoteVu || comparePath1Window()))
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            vif1_regs.mask = src.read32(pos);
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            src.copy(vif1_regs.row, pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            src.copy(vif1_regs.col, pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && mpgBytes > 0 && !ps2xvu::queueing())
            {
                uint32_t copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                    copyBytes = PS2_VU1_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    src.copy(m_vu1Code + destAddr, pos, copyBytes);
                    markVU1CodeModified();
                }
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;

            if (qwCount > 0)
            {
                const bool directHl = (opcode == VIF_DIRECTHL);
                const uint8_t *direct = src.ptr(pos, qwCount * 16u);
                if (!remoteVu)
                    submitGifPacket(GifPathId::Path2, direct, qwCount * 16, true, directHl);

                const uint32_t pendingImageQw = pendingGifImageQwc(direct, qwCount * 16u);
                if (pendingImageQw != 0u)
                {
                    m_vif1PendingPath2ImageQwc = pendingImageQw;
                    m_vif1PendingPath2DirectHl = directHl;
                }
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            // Remote VU: the host's VIF1 fills its own VU1 memory; only the size matters here.
            if (!remoteVu && m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = src.ptr(pos, totalBytes);
                uint32_t srcIndex = 0u;
                if (!maskEnable && (vif1_regs.mode & 3u) == 0u && cl >= wl && vl != 3u && components >= 2)
                {
                    // The usual case: nothing masked or added (V2/V3/V4, any element size)
                    for (uint32_t i = 0, block = 0, inBlock = 0; i < writeVectorCount; ++i)
                    {
                        uint8_t *dst = m_vu1Data + ((vuAddr + block * cl + inBlock) & 0x3FFu) * 16u;
                        const uint8_t *in = srcBase + i * bytesPerVector;
                        if (++inBlock == wl)
                        {
                            inBlock = 0;
                            ++block;
                        }
                        if (vl == 0u)
                        {
                            if (components == 4)
                                std::memcpy(dst, in, 16);
                            else if (components == 3)
                            {
                                std::memcpy(dst, in, 8);
                                std::memcpy(dst + 8, in + 8, 4);
                            }
                            else
                                std::memcpy(dst, in, 8);
                            continue;
                        }
                        uint32_t out[4];
                        std::memcpy(out, dst, 16);
                        for (int c = 0; c < components; ++c)
                        {
                            if (vl == 1u)
                            {
                                uint16_t raw;
                                std::memcpy(&raw, in + c * 2, 2);
                                out[c] = zeroExtend ? raw : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                            }
                            else
                                out[c] = zeroExtend ? in[c] : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(in[c])));
                        }
                        std::memcpy(dst, out, 16);
                    }
                    pos += totalBytes;
                    continue;
                }
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = packed & 0x1Fu;
                        decompressed[1] = (packed >> 5) & 0x1Fu;
                        decompressed[2] = (packed >> 10) & 0x1Fu;
                        decompressed[3] = (packed >> 15) & 0x01u;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
    // Everything handed to this VIF is consumed (commands split across DMA packets continue
    // in the host's VIF1, which keeps that state).
    forwardUpTo(sizeBytes);
    // The list ends with PATH3 unmasked: the rest of the queued PATH3 flows after it.
    if (!m_path3Masked && !m_path3MaskedFifo.empty())
    {
        // DIRECT only at a command boundary of the host's VIF1 (a command may continue in the
        // next DMA packet)
        g_path3ViaVif1Direct = pos == sizeBytes && m_vif1PendingPath2ImageQwc == 0u && path3ViaVif1Direct();
        flushMaskedPath3Packets();
        g_path3ViaVif1Direct = false;
    }
}

template void PS2Memory::processVIF1Source(const ps2_vif1_source::Contiguous &);
template void PS2Memory::processVIF1Source(const ps2_vif1_source::Segmented &);
