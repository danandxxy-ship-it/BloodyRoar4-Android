#include "vu_worker.h"
#include "ps2_runtime.h"
#include "ps2x/host_intrin.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "vif1_irq_queue.h"
#include "iop_command_bridge.h"
#include "ps2_interpreter.h"
#include "gs/gs_dump_writer.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/iop_audio.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#if defined(_WIN32)
// winmm timer resolution (declared here: <windows.h> clashes with raylib in this file).
extern "C" __declspec(dllimport) unsigned int __stdcall timeBeginPeriod(unsigned int uPeriod);
extern "C" __declspec(dllimport) unsigned int __stdcall timeEndPeriod(unsigned int uPeriod);
#pragma comment(lib, "winmm.lib")
#endif
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <cmath>
#include <unordered_set>
#include "ps2x/host_intrin.h"

#if defined(__ANDROID__)
Rectangle ps2xAndroidGameRect();  // ps2_android_runtime.cpp
void ps2xAndroidOverlayDraw();    // ps2_android_runtime.cpp
extern std::atomic<int> g_ps2xReal;
bool ps2xGsGpuPictureChanged();
static bool s_madeBetween = false;
static uint64_t s_pictureSerial = 0;
#endif

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

extern std::atomic<uint32_t> g_ps2ProfLastGuestFn; // ps2_crash_handler.cpp (sampling profiler)

namespace
{
    // Plays the emulated SPU2 mix (ps2x::iop::readAudioFrames) through a 48 kHz stereo raylib
    // stream, pumped from the host frame loop. PS2X_AUDIO=0 disables it.
    struct HostSpu2Output
    {
        static constexpr unsigned kFrames = 1024u;      // per raylib sub-buffer (~21 ms)
        static constexpr size_t kMaxQueued = 9600u;     // keep latency under ~200 ms
        static constexpr size_t kTrimTo = 2400u;
        AudioStream stream{};
        bool ready = false;
        std::vector<int16_t> buffer;
        // PS2X_WAVCAP=<file.wav>: also record what goes to the device (16-bit stereo 48 kHz), e.g. to mux with
        // a screen recording. <file>.start holds the wall clock (Unix ms) of the first recorded sample.
        FILE *wav = nullptr;
        uint64_t wavBytes = 0;

        static void writeWavHeader(FILE *f, uint64_t dataBytes)
        {
            const uint32_t data = static_cast<uint32_t>(std::min<uint64_t>(dataBytes, 0xFFFFFFF0ull));
            const uint32_t riff = data + 36u, fmtSize = 16u, rate = 48000u, byteRate = rate * 4u;
            const uint16_t pcm = 1u, channels = 2u, align = 4u, bits = 16u;
            std::fseek(f, 0, SEEK_SET);
            std::fwrite("RIFF", 1, 4, f); std::fwrite(&riff, 4, 1, f); std::fwrite("WAVEfmt ", 1, 8, f);
            std::fwrite(&fmtSize, 4, 1, f); std::fwrite(&pcm, 2, 1, f); std::fwrite(&channels, 2, 1, f);
            std::fwrite(&rate, 4, 1, f); std::fwrite(&byteRate, 4, 1, f); std::fwrite(&align, 2, 1, f);
            std::fwrite(&bits, 2, 1, f); std::fwrite("data", 1, 4, f); std::fwrite(&data, 4, 1, f);
            std::fseek(f, 0, SEEK_END);
        }

        void capture(const int16_t *samples, size_t frames)
        {
            static const char *s_path = std::getenv("PS2X_WAVCAP");
            if (!s_path || !s_path[0])
                return;
            if (!wav)
            {
                wav = std::fopen(s_path, "wb");
                if (!wav)
                {
                    s_path = nullptr;
                    return;
                }
                writeWavHeader(wav, 0);
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch()).count();
                if (FILE *start = std::fopen((std::string(s_path) + ".start").c_str(), "w"))
                {
                    std::fprintf(start, "%lld\n", static_cast<long long>(ms));
                    std::fclose(start);
                }
            }
            std::fwrite(samples, sizeof(int16_t), frames * 2u, wav);
            wavBytes += frames * 4u;
            if (wavBytes % (48000u * 4u) < frames * 4u) // about once a second
            {
                writeWavHeader(wav, wavBytes);
                std::fflush(wav);
            }
        }

        void start()
        {
            const char *env = std::getenv("PS2X_AUDIO");
            if ((env && env[0] == '0') || !IsAudioDeviceReady())
                return;
            SetAudioStreamBufferSizeDefault(static_cast<int>(kFrames));
            stream = LoadAudioStream(48000u, 16u, 2u);
            ready = IsAudioStreamValid(stream);
            if (!ready)
                return;
            buffer.assign(static_cast<size_t>(kFrames) * 2u, 0);
            PlayAudioStream(stream);
        }

        // Fills buffer with kFrames. When the queue keeps growing (the SPU2 runs a little ahead of the phone's sound) it is
        // played up to 5% faster until it is short again, instead of piling up to kMaxQueued and jumping 150 ms.
        // Returns how many of the kFrames are sound (the rest is silence).
        size_t readAtRate(size_t queued)
        {
            queueAverage += (static_cast<double>(queued) - queueAverage) * 0.05;
            const double rate = 1.0 + 0.05 * std::clamp((queueAverage - 2600.0) / 2500.0, 0.0, 1.0);
            const double end = fraction + kFrames * rate;
            const size_t need = static_cast<size_t>(end);
            input.assign((need + 1u) * 2u, 0);
            input[0] = last[0];
            input[1] = last[1];
            const size_t got = ps2x::iop::readAudioFrames(input.data() + 2, need);
            for (unsigned i = 0; i < kFrames; ++i)
            {
                const double at = fraction + i * rate;
                const size_t k = std::min(static_cast<size_t>(at), need - 1u);
                const double f = at - static_cast<double>(k);
                for (unsigned c = 0; c < 2u; ++c)
                    buffer[i * 2u + c] = static_cast<int16_t>(input[k * 2u + c] + (input[(k + 1u) * 2u + c] - input[k * 2u + c]) * f);
            }
            last[0] = input[need * 2u];
            last[1] = input[need * 2u + 1u];
            fraction = end - static_cast<double>(need);
            return got >= need ? kFrames : std::min<size_t>(got, kFrames - 1u);
        }
        double queueAverage = 0.0, fraction = 0.0;
        int16_t last[2]{};
        std::vector<int16_t> input;

        void pump()
        {
            if (!ready)
                return;
            const size_t queued = ps2x::iop::queuedAudioFrames();
            if (queued > kMaxQueued)
            {
                std::vector<int16_t> discard((queued - kTrimTo) * 2u);
                (void)ps2x::iop::readAudioFrames(discard.data(), queued - kTrimTo);
                stats.discarded += queued - kTrimTo;
            }
#if defined(__EMSCRIPTEN__)
            // Browser: the ring buffer takes any amount, so only real samples go out (no zero
            // padding, which sounds like crackles); the page's worklet absorbs the jitter.
            for (;;)
            {
                const size_t got = ps2x::iop::readAudioFrames(buffer.data(), kFrames);
                if (got == 0)
                    break;
                UpdateAudioStream(stream, buffer.data(), static_cast<int>(got));
                if (got < kFrames)
                    break;
            }
            return;
#endif
            while (IsAudioStreamProcessed(stream))
            {
                const size_t got = readAtRate(queued);
                capture(buffer.data(), kFrames);
                UpdateAudioStream(stream, buffer.data(), static_cast<int>(kFrames));
                stats.blocks++;
                if (got < kFrames)
                {
                    stats.shortBlocks++;
                    stats.padded += kFrames - got;
                }
            }
            report(queued);
        }

        // [audiostats] every 5 s: blocks sent to the device, how many were short (the rest is silence: a crackle) and by
        // how much, what was thrown away to keep latency down, and the SPU2 queue's range.
        struct Stats
        {
            uint64_t blocks = 0, shortBlocks = 0, padded = 0, discarded = 0;
            size_t queueMin = SIZE_MAX, queueMax = 0;
            std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        } stats;
        void report(size_t queued)
        {
            stats.queueMin = std::min(stats.queueMin, queued);
            stats.queueMax = std::max(stats.queueMax, queued);
            const auto now = std::chrono::steady_clock::now();
            if (now - stats.t0 < std::chrono::seconds(5))
                return;
            std::fprintf(stderr, "[audio] 5 s: %llu blocks, %llu short (%.1f ms of silence added), %.1f ms discarded, queue %zu..%zu frames\n",
                         static_cast<unsigned long long>(stats.blocks), static_cast<unsigned long long>(stats.shortBlocks),
                         stats.padded / 48.0, stats.discarded / 48.0, stats.queueMin == SIZE_MAX ? 0 : stats.queueMin, stats.queueMax);
            stats = Stats{};
        }

        void stop()
        {
            if (wav)
            {
                writeWavHeader(wav, wavBytes);
                std::fclose(wav);
                wav = nullptr;
            }
            if (!ready)
                return;
            StopAudioStream(stream);
            UnloadAudioStream(stream);
            ready = false;
        }
    };
}

uint32_t g_ps2WriteWatch[4] = {};
uint32_t g_ps2WriteWatchCount = []() -> uint32_t
{
    const char *env = std::getenv("PS2X_WATCH_ADDR");
    uint32_t count = 0u;
    while (env && *env && count < 4u)
    {
        char *end = nullptr;
        const unsigned long value = std::strtoul(env, &end, 0);
        if (end == env)
            break;
        g_ps2WriteWatch[count++] = static_cast<uint32_t>(value) & PS2_RAM_MASK;
        env = (*end == ',') ? end + 1 : end;
    }
    return count;
}();

void ps2ReportWatchedWrite(uint32_t guestAddr, uint32_t size, uint64_t valueLo, const char *op, const R5900Context *ctx)
{
    // PS2X_WATCH_VALUE=0x..: only report writes of that (low 32-bit) value.
    static const int64_t s_onlyValue = []() -> int64_t
    {
        const char *env = std::getenv("PS2X_WATCH_VALUE");
        return env ? static_cast<int64_t>(std::strtoull(env, nullptr, 0)) : -1;
    }();
    if (s_onlyValue >= 0 && static_cast<uint32_t>(valueLo) != static_cast<uint32_t>(s_onlyValue))
        return;
    static std::atomic<uint32_t> s_reports{0u};
    if (s_reports.fetch_add(1u, std::memory_order_relaxed) >= 2000u)
        return;
    std::fprintf(stderr, "[watch] %s addr=0x%X size=%u value=0x%llX pc=0x%X ra=0x%X\n", op ? op : "write", guestAddr, size,
                 static_cast<unsigned long long>(valueLo), ctx ? ctx->pc : 0u,
                 ctx ? static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)) : 0u);
}

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

#if defined(__ANDROID__)
    DispatchHistory g_dispatchHistory; // (only the game thread runs guest code; thread_local costs a call there)
#else
    thread_local DispatchHistory g_dispatchHistory;
#endif

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    // PS2X_DISPATCH_TRACE="seconds,count": log the next `count` guest dispatches once the run
    // loop has been running for `seconds` (armed from PS2Runtime::run's tick loop).
    std::atomic<int32_t> g_dispatchTraceRemaining{0};

    void pushDispatchPc(uint32_t pc)
    {
        g_ps2ProfLastGuestFn.store(pc, std::memory_order_relaxed);
        if (g_dispatchTraceRemaining.load(std::memory_order_relaxed) > 0 &&
            g_dispatchTraceRemaining.fetch_sub(1, std::memory_order_relaxed) > 0)
        {
            std::fprintf(stderr, "[dispatch] 0x%X\n", pc);
        }
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    void maybeArmDispatchTrace()
    {
        static const auto s_runStart = std::chrono::steady_clock::now();
        static bool s_armed = false;
        static double s_seconds = 0.0;
        static int s_count = -1;
        if (s_count < 0)
        {
            s_count = 0;
            if (const char *env = std::getenv("PS2X_DISPATCH_TRACE"))
                std::sscanf(env, "%lf,%d", &s_seconds, &s_count);
        }
        if (!s_armed && s_count > 0 &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_runStart).count() >= s_seconds)
        {
            s_armed = true;
            std::fprintf(stderr, "[dispatch] --- trace armed ---\n");
            g_dispatchTraceRemaining.store(s_count, std::memory_order_relaxed);
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

#if defined(__ANDROID__)
bool ps2xGsGpuActive();
uint32_t ps2xGsGpuPicture(int &w, int &h, int &texW, int &texH, uint64_t &serial, bool between, bool &madeBetween);
// 120 pictures a second: the game's 60 and one made between each two (PS2X_FPS120=0 off; needs a screen running above 100 Hz)
static const bool s_fps120 = [] { const char *e = std::getenv("PS2X_FPS120"); return !(e && *e == '0'); }();
static uint32_t s_betweenCount = 0u;
static bool screenIsFast()
{
    static auto last = std::chrono::steady_clock::now();
    static double avg = 16.7;
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    avg += (std::min(ms, 40.0) - avg) * 0.03;
    return avg < 11.5;
}
#endif
static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
#if defined(__ANDROID__)
    if (ps2xGsGpuActive())
    {
        int w = 0, h = 0, tw = 0, th = 0;
        uint64_t serial = 0;
        bool madeBetween = false;
        const uint32_t id = ps2xGsGpuPicture(w, h, tw, th, serial, s_fps120 && screenIsFast(), madeBetween);
        s_betweenCount += madeBetween ? 1u : 0u;
        s_madeBetween = madeBetween;
        s_pictureSerial = serial;
        if (id)
        {
            tex = Texture2D{id, w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            outWidth = static_cast<uint32_t>(w);
            outHeight = static_cast<uint32_t>(h);
        }
        return;
    }
#endif
    if (!needsLatch && s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

#include "iop_worker.inl"

namespace ps2_iop_bridge
{
    namespace
    {
        std::atomic<ps2x::iop::IopSubsystem *> g_activeSubsystem{nullptr};
    }

    void setActiveSubsystem(ps2x::iop::IopSubsystem *subsystem)
    {
        g_activeSubsystem.store(subsystem, std::memory_order_release);
    }

    bool deliverEeCommand(uint32_t commandId, const void *packet, size_t packetSize)
    {
        ps2x::iop::IopSubsystem *subsystem = g_activeSubsystem.load(std::memory_order_acquire);
        ps2xiop::sync();
        return subsystem && subsystem->deliverEeCommand(commandId, packet, packetSize);
    }
}

void ps2InstallCrashHandler(std::string (*describeGuestState)()); // ps2_crash_handler.cpp
void ps2StartSamplingProfilerForCurrentThread();                   // ps2_crash_handler.cpp
extern thread_local uint32_t g_ps2GuestCallDepth;
extern thread_local uint32_t g_ps2LastGuestPc;

PS2Runtime::PS2Runtime()
{
    ps2InstallCrashHandler([]() -> std::string { return formatDispatchHistory(); });
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>((ps2xiop::g_host.to = m_iopHost.get(), ps2xiop::g_host));
    ps2_iop_bridge::setActiveSubsystem(m_iopSubsystem.get());

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    ps2_iop_bridge::setActiveSubsystem(nullptr);
    try
    {
        requestStop();
        ps2xiop::stop();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    ps2xiop::sync();
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    ps2xiop::sync();
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    ps2xiop::sync();
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    ps2xiop::sync();
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    ps2xiop::sync();
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    ps2xiop::sync();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    ps2xiop::sync();
    m_iopSubsystem->onSifTransfer(transfer);
}

// Frame-budget counters (rdtsc ticks spent by the EE thread in runtime work), read by the game
// override's PS2X_NBA_FRAME_LOG report. Only the EE thread writes them.
uint64_t g_ps2StatIopTicks = 0;
uint64_t g_ps2StatVif1Ticks = 0;
uint64_t g_ps2StatRingTicks = 0;
uint64_t g_ps2StatRingWaitTicks = 0;

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    const uint64_t start = ps2xStatTicks();
    if (!ps2xiop::advance(eeCycles))
        m_iopSubsystem->runEeCycles(eeCycles);
    g_ps2StatIopTicks += ps2xStatTicks() - start;
}

void PS2Runtime::resetIop()
{
    ps2xiop::sync();
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    ps2xiop::sync();
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    ps2xiop::sync();
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    ps2xiop::sync();
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    ps2xiop::sync();
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    ps2xiop::sync();
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    ps2xiop::start(*m_iopSubsystem);
    m_vu0.reset();
    m_vu1.reset();
#if defined(__ANDROID__)
    ps2xvu::start(m_memory, m_vu1, m_gs, m_gifArbiter);
#endif

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
#if defined(_WIN32)
    // 1 ms timer resolution for the whole process: the EE scheduler sleeps until the next vblank
    // with condition_variable::wait_until, which on the default 15.6 ms Windows tick woke up late
    // now and then -> the game missed its frame (26-28 ms hitches, 56-58 internal fps).
    static const bool s_timerResolution = []
    {
        const char *off = std::getenv("PS2X_TIMER_RES");
        if (off && *off == '0')
            return false;
        timeBeginPeriod(1);
        std::atexit([] { timeEndPeriod(1); });
        return true;
    }();
    (void)s_timerResolution;
#endif
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        // With the PCSX2 GS host drawing the game (PS2X_GS_LIVE=1) this window only keeps the
        // audio device and gamepad polling alive, so it stays hidden.
        const bool liveGs = ps2_gsdump::liveActive();
#if defined(__ANDROID__)
        (void)liveGs;
        InitWindow(0, 0, title); // the phone's own resolution: no upscaling, no letterbox by raylib
#else
        SetConfigFlags(liveGs ? FLAG_WINDOW_HIDDEN : FLAG_WINDOW_RESIZABLE);
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
#endif
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
#if defined(__ANDROID__)
        SetTargetFPS(s_fps120 ? 130 : 60); // at 120 the screen sets the pace
#else
        SetTargetFPS(60);
#endif
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    ps2xiop::sync();
    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }
    // PS2X_MC_ROOT: a separate memory card folder (e.g. a second instance with another account).
    if (const char *mcRoot = std::getenv("PS2X_MC_ROOT"); mcRoot && *mcRoot)
    {
        paths.mcRoot = std::filesystem::path(mcRoot);
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

// ---- Differential verification (PS2X_VERIFY=N) ----
// For the first N native calls of each guest function, the call is also run in the reference
// interpreter (ps2_interpreter::verifyCall) from the same registers over a copy-on-write view of
// RAM, and its final registers and written bytes are compared with what the recompiled code did.
// A mismatch pinpoints a mistranslated function. Calls the interpreter cannot model (syscalls,
// I/O, VU0 micro mode...) are skipped.
struct VerifyRun
{
    R5900Context entry;
    R5900Context expected;
    std::vector<std::pair<uint32_t, uint8_t>> writes;
};

namespace
{
    struct VerifyState
    {
        int perFunction = 0;
        std::unordered_map<uint32_t, uint32_t> attempts;
        std::unordered_set<uint32_t> reported;
        uint64_t verified = 0, skipped = 0, mismatched = 0;
        int depth = 0;
    };

    VerifyState &verifyState()
    {
        static VerifyState state = []
        {
            VerifyState s;
            if (const char *env = std::getenv("PS2X_VERIFY"))
                s.perFunction = std::atoi(env);
            return s;
        }();
        return state;
    }

    bool floatsMatch(uint32_t a, uint32_t b)
    {
        if (a == b)
            return true;
        float fa, fb;
        std::memcpy(&fa, &a, 4);
        std::memcpy(&fb, &b, 4);
        if (!std::isfinite(fa) || !std::isfinite(fb))
            return std::fabs(fa) >= 1e38f && std::fabs(fb) >= 1e38f && std::signbit(fa) == std::signbit(fb);
        if (std::fabs(fa) >= 1e37f && std::fabs(fb) >= 1e37f && std::signbit(fa) == std::signbit(fb))
            return true;
        const float scale = std::max(std::max(std::fabs(fa), std::fabs(fb)), 1e-20f);
        return std::fabs(fa - fb) <= scale * 2e-5f;
    }
}

static std::unique_ptr<VerifyRun> beginVerify(PS2Runtime *runtime, uint8_t *rdram, const R5900Context *ctx, uint32_t targetPc, uint32_t returnPc)
{
    VerifyState &state = verifyState();
    if (state.perFunction <= 0 || state.depth > 0)
        return nullptr;
    // PS2X_VERIFY_FROM=<seconds>: only verify calls made after that point of the run, to focus
    // the per-function budget on one phase (e.g. a stalled load).
    static const double verifyFrom = [] { const char *e = std::getenv("PS2X_VERIFY_FROM"); return e ? std::atof(e) : 0.0; }();
    static const auto verifyOrigin = std::chrono::steady_clock::now();
    if (verifyFrom > 0.0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - verifyOrigin).count() < verifyFrom)
        return nullptr;
    uint32_t &attempts = state.attempts[targetPc];
    if (attempts >= static_cast<uint32_t>(state.perFunction))
        return nullptr;
    ++attempts;
    ++state.depth;
    auto run = std::make_unique<VerifyRun>();
    run->entry = *ctx;
    const bool ok = ps2_interpreter::verifyCall(rdram, *ctx, runtime, returnPc, run->expected, run->writes);
    --state.depth;
    if (!ok)
    {
        ++state.skipped;
        return nullptr;
    }
    return run;
}

static void finishVerify(const VerifyRun &run, const uint8_t *rdram, const R5900Context &actual, uint32_t targetPc)
{
    VerifyState &state = verifyState();
    ++state.verified;
    std::ostringstream diffs;
    int count = 0;
    auto note = [&](const std::string &text)
    {
        if (count < 12)
            diffs << " " << text;
        ++count;
    };
    auto hex = [](uint64_t v)
    {
        std::ostringstream o;
        o << "0x" << std::hex << v;
        return o.str();
    };

    // By default only what the MIPS EABI lets a caller observe is compared: v0/v1, f0, the
    // callee-saved GPRs/FPRs, VU0 state (games keep matrices in VU0 across calls) and memory
    // outside the callee's dead stack frame. PS2X_VERIFY_STRICT=1 compares everything.
    static const bool strict = [] { const char *e = std::getenv("PS2X_VERIFY_STRICT"); return e && *e == '1'; }();
    const uint32_t entrySp = static_cast<uint32_t>(_mm_cvtsi128_si32(run.entry.r[29]));
    auto observableGpr = [&](int r)
    {
        return strict || r == 2 || (r >= 16 && r <= 23) || r == 28 || r == 29 || r == 30;
    };
    auto observableFpr = [&](int f)
    {
        return strict || f == 0 || f >= 20;
    };

    for (int r = 1; r < 32; ++r)
    {
        if (r == 26 || r == 27 || !observableGpr(r))
            continue;
        alignas(16) uint64_t e[2], a[2];
        _mm_store_si128(reinterpret_cast<__m128i *>(e), run.expected.r[r]);
        _mm_store_si128(reinterpret_cast<__m128i *>(a), actual.r[r]);
        if (!strict && (r == 2 || r == 3))
            e[1] = a[1];
        if (e[0] != a[0] || e[1] != a[1])
            note("r" + std::to_string(r) + "=" + hex(a[0]) + (a[1] != e[1] ? ":" + hex(a[1]) : std::string()) +
                 "(interp " + hex(e[0]) + (a[1] != e[1] ? ":" + hex(e[1]) : std::string()) + ")");
    }
    if (strict && (run.expected.hi != actual.hi || run.expected.lo != actual.lo))
        note("hi/lo=" + hex(actual.hi) + "/" + hex(actual.lo) + "(interp " + hex(run.expected.hi) + "/" + hex(run.expected.lo) + ")");
    if (strict && (run.expected.hi1 != actual.hi1 || run.expected.lo1 != actual.lo1))
        note("hi1/lo1=" + hex(actual.hi1) + "/" + hex(actual.lo1) + "(interp " + hex(run.expected.hi1) + "/" + hex(run.expected.lo1) + ")");
    for (int f = 0; f < 32; ++f)
    {
        if (!observableFpr(f))
            continue;
        uint32_t e, a;
        std::memcpy(&e, &run.expected.f[f], 4);
        std::memcpy(&a, &actual.f[f], 4);
        if (!floatsMatch(e, a))
            note("f" + std::to_string(f) + "=" + std::to_string(actual.f[f]) + "(interp " + std::to_string(run.expected.f[f]) + ")");
    }
    if (strict && (run.expected.fcr31 & 0x00800000u) != (actual.fcr31 & 0x00800000u))
        note("fcc=" + std::to_string((actual.fcr31 >> 23) & 1u) + "(interp " + std::to_string((run.expected.fcr31 >> 23) & 1u) + ")");
    for (int v = 1; v < 32; ++v)
    {
        alignas(16) uint32_t e[4], a[4];
        std::memcpy(e, &run.expected.vu0_vf[v], 16);
        std::memcpy(a, &actual.vu0_vf[v], 16);
        for (int lane = 0; lane < 4; ++lane)
        {
            if (!floatsMatch(e[lane], a[lane]))
            {
                float fe, fa;
                std::memcpy(&fe, &e[lane], 4);
                std::memcpy(&fa, &a[lane], 4);
                note("vf" + std::to_string(v) + "." + "xyzw"[lane] + "=" + std::to_string(fa) + "(interp " + std::to_string(fe) + ")");
            }
        }
    }
    {
        uint32_t e, a;
        std::memcpy(&e, &run.expected.vu0_q, 4);
        std::memcpy(&a, &actual.vu0_q, 4);
        if (!floatsMatch(e, a))
            note("Q=" + std::to_string(actual.vu0_q) + "(interp " + std::to_string(run.expected.vu0_q) + ")");
    }
    for (int i = 1; i < 16; ++i)
        if (run.expected.vi[i] != actual.vi[i])
            note("vi" + std::to_string(i) + "=" + hex(actual.vi[i]) + "(interp " + hex(run.expected.vi[i]) + ")");

    uint32_t memDiffs = 0u;
    uint32_t firstMemDiff = 0u;
    for (const auto &[address, value] : run.writes)
    {
        if (!strict && address < entrySp && address + 0x10000u >= entrySp)
            continue; // the callee's own (now dead) stack frame
        if (rdram[address & PS2_RAM_MASK] != value)
        {
            if (memDiffs++ == 0u)
                firstMemDiff = address;
        }
    }
    if (memDiffs != 0u)
        note("mem: " + std::to_string(memDiffs) + " bytes differ, first at " + hex(firstMemDiff) + " native=" +
             hex(rdram[firstMemDiff & PS2_RAM_MASK]) + "(interp " +
             hex(std::find_if(run.writes.begin(), run.writes.end(), [&](const auto &w) { return w.first == firstMemDiff; })->second) + ")");

    if (count > 0)
    {
        ++state.mismatched;
        if (state.reported.insert(targetPc).second && state.reported.size() <= 400u)
        {
            std::fprintf(stderr, "[verify] MISMATCH fn=0x%X ra=0x%X a0=0x%X a1=0x%X:%s%s\n", targetPc,
                         static_cast<uint32_t>(_mm_extract_epi32(run.entry.r[31], 0)),
                         static_cast<uint32_t>(_mm_extract_epi32(run.entry.r[4], 0)),
                         static_cast<uint32_t>(_mm_extract_epi32(run.entry.r[5], 0)),
                         diffs.str().c_str(), count > 12 ? " ..." : "");
        }
    }
    if ((state.verified % 2000u) == 0u)
    {
        std::fprintf(stderr, "[verify] verified=%llu mismatched=%llu skipped=%llu functions=%zu\n",
                     static_cast<unsigned long long>(state.verified), static_cast<unsigned long long>(state.mismatched),
                     static_cast<unsigned long long>(state.skipped), state.attempts.size());
    }
}

const char *ps2DispatchHistoryText()
{
    static thread_local std::string text;
    text = formatDispatchHistory();
    return text.c_str();
}

extern std::atomic<uint64_t> g_ps2EeCycleNow; // EeScheduler.cpp

void ps2UpdateCop0Count(R5900Context *ctx)
{
    // [det] PS2X_DETERMINISTIC=1: Count is the emulated EE cycle, the same on every machine and every run
    static const bool s_det = [] { const char *e = std::getenv("PS2X_DETERMINISTIC"); return e && *e == '1'; }();
    if (s_det)
    {
        ctx->cop0_count = static_cast<uint32_t>(g_ps2EeCycleNow.load(std::memory_order_relaxed));
        return;
    }
    // The TSC is read on every guest dispatch, so it is converted to EE cycles with a ratio
    // calibrated once against the steady clock instead of calling the clock each time.
    struct CountClock
    {
        uint64_t tscBase;
        double eeCyclesPerTick;
        CountClock()
        {
            const auto t0 = std::chrono::steady_clock::now();
            const uint64_t c0 = __rdtsc();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const auto t1 = std::chrono::steady_clock::now();
            const uint64_t c1 = __rdtsc();
            const double seconds = std::chrono::duration<double>(t1 - t0).count();
            const double tscHz = (c1 > c0 && seconds > 0.0) ? static_cast<double>(c1 - c0) / seconds : 3.0e9;
            eeCyclesPerTick = 294912000.0 / tscHz;
            tscBase = c1;
        }
    };
    static const CountClock clock;
    ctx->cop0_count = static_cast<uint32_t>(static_cast<uint64_t>(static_cast<double>(__rdtsc() - clock.tscBase) * clock.eeCyclesPerTick));
}

// PS2X_CALL_WATCH="0xADDR,0xADDR,...": logs the first calls of the listed guest functions
// (caller, arguments, time) to stderr, to follow game logic without a debugger.
namespace
{
    struct CallWatch
    {
        uint32_t addr[32];
        uint32_t hits[32];
        int count = 0;
    };

    CallWatch &callWatch()
    {
        static CallWatch watch = []
        {
            CallWatch w{};
            if (const char *env = std::getenv("PS2X_CALL_WATCH"))
            {
                std::string list(env);
                size_t pos = 0;
                while (pos < list.size() && w.count < 32)
                {
                    size_t next = list.find(',', pos);
                    if (next == std::string::npos)
                        next = list.size();
                    const std::string item = list.substr(pos, next - pos);
                    if (!item.empty())
                        w.addr[w.count++] = static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 16));
                    pos = next + 1;
                }
            }
            return w;
        }();
        return watch;
    }

    // PS2X_CALL_HIST="startSec,durationSec[,file]": counts every guest call (target, call site)
    // in the window, with the v0 each returned, then writes the table sorted by count. Functions
    // polled every frame that always return the same value show what the game is waiting for.
    struct CallHistEntry
    {
        uint64_t count = 0;
        uint32_t firstV0 = 0;
        uint32_t lastV0 = 0;
        bool v0Varies = false;
        bool returned = false;
    };

    struct CallHist
    {
        bool configured = false;
        bool enabled = false;
        bool active = false;
        bool written = false;
        double start = 0.0, duration = 0.0;
        std::string file;
        std::chrono::steady_clock::time_point origin;
        std::unordered_map<uint64_t, CallHistEntry> entries;
    };

    CallHist &callHist()
    {
        static CallHist hist = []
        {
            CallHist h;
            h.origin = std::chrono::steady_clock::now();
            if (const char *env = std::getenv("PS2X_CALL_HIST"))
            {
                char file[260] = {};
                const int n = std::sscanf(env, "%lf,%lf,%259s", &h.start, &h.duration, file);
                h.enabled = n >= 2;
                h.file = (n >= 3) ? file : "call_hist.txt";
            }
            h.configured = true;
            return h;
        }();
        return hist;
    }

    CallHistEntry *callHistBegin(uint32_t targetPc, uint32_t sourcePc)
    {
        CallHist &h = callHist();
        if (!h.enabled || h.written)
            return nullptr;
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - h.origin).count();
        if (t < h.start)
            return nullptr;
        if (t >= h.start + h.duration)
        {
            h.written = true;
            std::vector<std::pair<uint64_t, CallHistEntry>> rows(h.entries.begin(), h.entries.end());
            std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second.count > b.second.count; });
            if (FILE *f = std::fopen(h.file.c_str(), "w"))
            {
                std::fprintf(f, "count target site v0(first..last) varies\n");
                for (const auto &[key, e] : rows)
                {
                    std::fprintf(f, "%llu 0x%X 0x%X %s0x%X..0x%X %s\n", static_cast<unsigned long long>(e.count),
                                 static_cast<uint32_t>(key >> 32), static_cast<uint32_t>(key), e.returned ? "" : "noret ",
                                 e.firstV0, e.lastV0, e.v0Varies ? "varies" : "const");
                }
                std::fclose(f);
            }
            std::fprintf(stderr, "[callhist] wrote %zu rows to %s\n", rows.size(), h.file.c_str());
            return nullptr;
        }
        CallHistEntry &e = h.entries[(static_cast<uint64_t>(targetPc) << 32) | sourcePc];
        ++e.count;
        return &e;
    }

    void callHistEnd(CallHistEntry *e, const R5900Context *ctx)
    {
        const uint32_t v0 = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[2]));
        if (!e->returned)
        {
            e->returned = true;
            e->firstV0 = v0;
        }
        else if (v0 != e->lastV0)
        {
            e->v0Varies = true;
        }
        e->lastV0 = v0;
    }

    void noteWatchedCall(const R5900Context *ctx, uint32_t targetPc, uint32_t sourcePc)
    {
        CallWatch &w = callWatch();
        for (int i = 0; i < w.count; ++i)
        {
            if (w.addr[i] != targetPc)
                continue;
            const uint32_t n = ++w.hits[i];
            if (n <= 40u || (n & (n - 1u)) == 0u)
            {
                static const auto start = std::chrono::steady_clock::now();
                const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                std::fprintf(stderr, "[call] fn=0x%X #%u from=0x%X a0=0x%X a1=0x%X a2=0x%X a3=0x%X f12=%g t=%.2f\n",
                             targetPc, n, sourcePc,
                             static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4])), static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5])),
                             static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[6])), static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[7])),
                             ctx->f[12], t);
            }
            return;
        }
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
    // Web: every guest jal comes through here (millions per second). With the debug hooks off
    // (they need PS2X_* variables, which the browser never sets) a call to a recompiled function
    // only needs the safe point and one table lookup; anything else takes the full path below.
    static const bool s_debugHooks = callWatch().count != 0 || std::getenv("PS2X_DUMP_ON_CALL") != nullptr ||
                                     verifyState().perFunction > 0 || callHist().enabled;
    if (isCall && !s_debugHooks && targetPc >= 0x80000u)
    {
        uint32_t slot = 0u;
        const RecompiledFunction fastFn = generatedFunctionTableSlot(targetPc, slot) ? g_ps2RecompiledFunctionTable[slot] : nullptr;
        if (fastFn != nullptr)
        {
            if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
                return false;
            pushDispatchPc(targetPc);
            const uint32_t entrySp = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[29]));
            fastFn(rdram, ctx, this);
            if (isStopRequested() || ctx->pc == 0u)
                return false;
            if (ctx->pc == targetPc && static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[29])) == entrySp &&
                static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31])) == fallthroughPc)
                ctx->pc = fallthroughPc;
            return ctx->pc == fallthroughPc;
        }
    }
#endif
    // COP0 Count is refreshed by the generated mfc0 $9 itself (cop0_translator / fix_cop0_count.ps1).
    if (callWatch().count != 0)
        noteWatchedCall(ctx, targetPc, sourcePc);
    if (targetPc < 0x80000u)
    {
        // Low memory holds no game code: this is a call through a null/garbage pointer.
        static int s_lowJumpLogs = 0;
        if (s_lowJumpLogs++ < 8)
        {
            std::fprintf(stderr, "[jump-low] target=0x%X from=0x%X ra=0x%X a0=0x%X sp=0x%X history=%s\n", targetPc, sourcePc,
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31])), static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4])),
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[29])), formatDispatchHistory().c_str());
            if (s_lowJumpLogs == 1)
            {
                // Full register file + EE RAM (PS2X_IOP_RAM_DUMP) of the first one, for post-mortem.
                for (int r = 0; r < 32; r += 4)
                    std::fprintf(stderr, "[jump-low]  r%02d=%08X r%02d=%08X r%02d=%08X r%02d=%08X\n",
                                 r, static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[r])),
                                 r + 1, static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[r + 1])),
                                 r + 2, static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[r + 2])),
                                 r + 3, static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[r + 3])));
                if (const char *path = std::getenv("PS2X_IOP_RAM_DUMP"))
                {
                    if (FILE *file = std::fopen((std::string(path) + ".lowjump.ee").c_str(), "wb"))
                    {
                        std::fwrite(rdram, 1, PS2_RAM_SIZE, file);
                        std::fclose(file);
                    }
                }
            }
        }
    }
    {
        // PS2X_DUMP_ON_CALL="hexaddr,n": write EE RAM to <PS2X_IOP_RAM_DUMP>.ee on the n-th call
        // of that guest function, to inspect state at an exact point (e.g. mid-movie).
        static uint32_t s_dumpFn = 0u, s_dumpAt = 0u, s_dumpHits = 0u;
        static const bool s_dumpConfigured = []
        {
            if (const char *env = std::getenv("PS2X_DUMP_ON_CALL"))
                std::sscanf(env, "%x,%u", &s_dumpFn, &s_dumpAt);
            return true;
        }();
        (void)s_dumpConfigured;
        if (s_dumpFn != 0u && targetPc == s_dumpFn && ++s_dumpHits == s_dumpAt)
        {
            if (const char *path = std::getenv("PS2X_IOP_RAM_DUMP"))
            {
                if (FILE *file = std::fopen((std::string(path) + ".ee").c_str(), "wb"))
                {
                    std::fwrite(rdram, 1, PS2_RAM_SIZE, file);
                    std::fclose(file);
                    std::fprintf(stderr, "[dump] EE RAM written at call #%u of 0x%X\n", s_dumpHits, s_dumpFn);
                }
            }
        }
    }

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc) && !ps2_interpreter::canInterpret(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    if (!hasFunction(targetPc) && ps2_interpreter::canInterpret(targetPc))
    {
        // Unwind to the EE scheduler, which runs the target in the fallback interpreter;
        // the callee's "jr ra" then resumes this caller at its registered return address.
        ctx->pc = targetPc;
        return false;
    }

    if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    RecompiledFunction targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint32_t entrySp = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[29]));
    struct GuestCallDepthGuard
    {
        GuestCallDepthGuard(uint32_t pc) { ++g_ps2GuestCallDepth; g_ps2LastGuestPc = pc; }
        ~GuestCallDepthGuard() { --g_ps2GuestCallDepth; }
    } depthGuard(targetPc);

    std::unique_ptr<VerifyRun> verify = beginVerify(this, rdram, ctx, targetPc, fallthroughPc);
    CallHistEntry *histEntry = callHistBegin(targetPc, sourcePc);
    targetFn(rdram, ctx, this);

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    // Host overrides may return without touching pc. A recursive guest function unwinding to
    // the scheduler at a nested call of itself also leaves pc == entry, but with its frame
    // allocated (sp moved): that is not a return, the caller must unwind too.
    if (ctx->pc == entryPc && static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[29])) == entrySp &&
        static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31])) == fallthroughPc)
    {
        ctx->pc = fallthroughPc;
    }

    if (histEntry && ctx->pc == fallthroughPc)
    {
        callHistEnd(histEntry, ctx);
    }

    if (verify && ctx->pc == fallthroughPc)
    {
        finishVerify(*verify, rdram, *ctx, targetPc);
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }

    // VIF1 i-bit: expose the interrupting VIFcode in VIF1_CODE and raise INTC 5 (VIF1).
    // The next queued one is only delivered after the guest cancels the stall (FBRST.STC).
    uint32_t vifCode = 0u;
    if (m_eeScheduler && ps2_vif1_irq::takeNext(vifCode))
    {
        constexpr uint32_t kVif1Code = 0x10003C80u;
        constexpr uint32_t kIntcVif1 = 5u;
        m_memory.writeIORegister(kVif1Code, vifCode);
        m_eeScheduler->dispatchIrq(false, kIntcVif1);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    return m_eeScheduler->checkpointDue(cycles);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

// PS2X_IOP_RAM_DUMP=<file>: write the 2 MB IOP RAM once (33rd [run:threads] line, ~330 s in),
// for offline disassembly of the loaded IRX modules.
static void maybeDumpIopRam(const PS2Runtime &runtime)
{
    // PS2X_IOP_RAM_DUMP_AT: which [run:threads] report (every ~10 s) triggers the dump.
    static int s_countdown = []
    {
        const char *at = std::getenv("PS2X_IOP_RAM_DUMP_AT");
        const int value = at ? std::atoi(at) : 0;
        return value > 0 ? value : 45;
    }();
    if (s_countdown <= 0 || --s_countdown != 0)
    {
        return;
    }
    std::string path;
#if defined(_MSC_VER)
    char *value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, "PS2X_IOP_RAM_DUMP") == 0 && value)
    {
        path = value;
        std::free(value);
    }
#else
    if (const char *value = std::getenv("PS2X_IOP_RAM_DUMP"))
    {
        path = value;
    }
#endif
    if (path.empty())
    {
        return;
    }
    std::vector<uint8_t> iopRam(2u * 1024u * 1024u);
    if (!runtime.readIopMemory(0u, iopRam.data(), iopRam.size()))
    {
        return;
    }
    if (FILE *file = std::fopen(path.c_str(), "wb"))
    {
        std::fwrite(iopRam.data(), 1, iopRam.size(), file);
        std::fclose(file);
    }
    // EE RAM next to it (<path>.ee), for locating code the game loads at runtime.
    if (FILE *file = std::fopen((path + ".ee").c_str(), "wb"))
    {
        std::fwrite(const_cast<PS2Runtime &>(runtime).memory().getRDRAM(), 1, PS2_RAM_SIZE, file);
        std::fclose(file);
    }
}

// PS2X_PEEK="5accf4:53f4:4;5af2a8": every ~2 s prints the u32 at each pointer chain. A chain
// "a:b:c" means read32(read32(a)+b)+c, i.e. each further offset dereferences the value so far.
static void printPeekChains(const uint8_t *ram)
{
    static const std::vector<std::vector<uint32_t>> chains = []
    {
        std::vector<std::vector<uint32_t>> parsed;
        const char *env = std::getenv("PS2X_PEEK");
        if (!env)
            return parsed;
        std::stringstream all(env);
        std::string chainText;
        while (std::getline(all, chainText, ';'))
        {
            std::vector<uint32_t> chain;
            std::stringstream parts(chainText);
            std::string part;
            while (std::getline(parts, part, ':'))
                chain.push_back(static_cast<uint32_t>(std::strtoul(part.c_str(), nullptr, 16)));
            if (!chain.empty())
                parsed.push_back(std::move(chain));
        }
        return parsed;
    }();
    if (chains.empty())
        return;
    auto read32 = [&](uint32_t address) -> uint32_t
    {
        address &= 0x1FFFFFFFu;
        if (address + 4u > PS2_RAM_SIZE)
            return 0xDEADBEEFu;
        uint32_t value;
        std::memcpy(&value, ram + address, 4);
        return value;
    };
    std::ostringstream line;
    line << "[peek]" << std::hex;
    for (const auto &chain : chains)
    {
        uint32_t address = chain[0];
        for (size_t i = 1; i < chain.size(); ++i)
            address = read32(address) + chain[i];
        line << " " << chain[0];
        for (size_t i = 1; i < chain.size(); ++i)
            line << ":" << chain[i];
        line << "=@" << address << "=" << read32(address);
    }
    std::fprintf(stderr, "%s\n", line.str().c_str());
}

// PS2X_DUMP_ADDR=0x... makes the periodic [run:threads] log dump 64 bytes of guest RAM.
static uint32_t readDebugDumpAddressFromEnv()
{
#if defined(_MSC_VER)
    char *value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, "PS2X_DUMP_ADDR") != 0 || !value)
    {
        return 0u;
    }
    const uint32_t parsed = static_cast<uint32_t>(std::strtoul(value, nullptr, 0));
    std::free(value);
    return parsed;
#else
    const char *env = std::getenv("PS2X_DUMP_ADDR");
    return env ? static_cast<uint32_t>(std::strtoul(env, nullptr, 0)) : 0u;
#endif
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        ps2StartSamplingProfilerForCurrentThread();
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    HostSpu2Output spu2Output;
    spu2Output.start();

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                maybeArmDispatchTrace();
                printPeekChains(m_memory.getRDRAM());
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

                // Per-thread state, to diagnose deadlocks (who waits on what).
                if ((tick % 600) == 0)
                {
                    std::ostringstream threads;
                    threads << "[run:threads] running=" << eeSnapshot.runningThreadId;
                    for (const auto &t : eeSnapshot.threads)
                    {
                        threads << " {id=" << t.id
                                << " st=" << static_cast<int>(t.status)
                                << " wait=" << static_cast<int>(t.waitReason) << ":" << t.waitId
                                << " prio=" << t.currentPriority
                                << std::hex << " pc=0x" << t.pc << " ra=0x" << t.ra
                                << " entry=0x" << t.entry << std::dec << "}";
                    }
                    for (const auto &s : eeSnapshot.semaphores)
                    {
                        if (s.waiters != 0u)
                        {
                            threads << " sema{id=" << s.id << " count=" << s.count
                                    << " max=" << s.maxCount << " waiters=" << s.waiters << "}";
                        }
                    }
                    // Optional guest memory dump: set PS2X_DUMP_ADDR=0x... to watch 64 bytes.
                    // Heuristic guest backtrace of the main thread: stack words that point right
                    // after a JAL/JALR inside the code region are likely return addresses.
                    {
                        const uint8_t *ram = m_memory.getRDRAM();
                        for (const auto &t : eeSnapshot.threads)
                        {
                            if (t.id != 1 || t.sp == 0u || t.sp >= PS2_RAM_SIZE)
                            {
                                continue;
                            }
                            threads << " bt1=[" << std::hex;
                            uint32_t found = 0;
                            for (uint32_t off = 0; off < 0x800u && found < 16u; off += 4u)
                            {
                                const uint32_t slot = t.sp + off;
                                if (slot + 4u > PS2_RAM_SIZE)
                                {
                                    break;
                                }
                                uint32_t value = 0;
                                std::memcpy(&value, ram + slot, sizeof(value));
                                if (value < 0x00100008u || value >= 0x0058FD2Cu || (value & 3u) != 0u ||
                                    !m_memory.isCodeAddress(value))
                                {
                                    continue;
                                }
                                uint32_t callInsn = 0;
                                std::memcpy(&callInsn, ram + value - 8u, sizeof(callInsn));
                                const bool isJal = (callInsn >> 26) == 0x03u;
                                const bool isJalr = (callInsn >> 26) == 0u && (callInsn & 0x3Fu) == 0x09u;
                                if (isJal || isJalr)
                                {
                                    threads << (found ? " " : "") << value;
                                    ++found;
                                }
                            }
                            threads << "]" << std::dec;
                        }
                    }
                    if (m_iopSubsystem)
                    {
                        threads << " iop=" << m_iopSubsystem->describeEmulatorThreads();

                        maybeDumpIopRam(*this);
                    }
                    // GIF DMA channel (D2) state: CHCR/MADR/QWC/TADR.
                    threads << std::hex << " gifdma{chcr=0x" << m_memory.readIORegister(0x1000A000u)
                            << " madr=0x" << m_memory.readIORegister(0x1000A010u)
                            << " qwc=0x" << m_memory.readIORegister(0x1000A020u)
                            << " tadr=0x" << m_memory.readIORegister(0x1000A030u) << "}" << std::dec;
                    static const uint32_t s_dumpAddr = readDebugDumpAddressFromEnv();
                    if (s_dumpAddr != 0u && s_dumpAddr + 64u <= PS2_RAM_SIZE)
                    {
                        const uint8_t *ram = m_memory.getRDRAM();
                        threads << " dump@0x" << std::hex << s_dumpAddr << "=[";
                        for (uint32_t i = 0; i < 64u; i += 4u)
                        {
                            uint32_t word = 0;
                            std::memcpy(&word, ram + s_dumpAddr + i, sizeof(word));
                            threads << (i ? " " : "") << word;
                        }
                        threads << "]" << std::dec;
                    }
                    RUNTIME_LOG(threads.str() << std::endl);
                }

            }
        });
        spu2Output.pump();
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        // With the PCSX2 GS host drawing the game (and in the browser, the page's) this window is hidden: building and
        // uploading a 640x512 picture from the runtime's VRAM every frame was most of this thread's time for nothing.
        if (!ps2_gsdump::liveActive())
            UploadFrame(frameTex, this, presentWidth, presentHeight);

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        const float scale = std::min(screenWidth / srcWidth, screenHeight / srcHeight);
        const float dstWidth = srcWidth * scale;
        const float dstHeight = srcHeight * scale;
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
#if defined(__ANDROID__)
        // The game's aspect ratio in the phone's safe area, then the on-screen controls (ps2_android_runtime.cpp).
        (void)dstWidth;
        (void)dstHeight;
        const Rectangle dstRect = ps2xAndroidGameRect();
        DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        ps2xAndroidOverlayDraw();
        {
            // Speed, every 5 s: frames shown by the phone, PS2 vblanks (60/s = full speed), pictures finished by the game.
            static auto s_since = std::chrono::steady_clock::now();
            static uint32_t s_shown = 0u;
            static uint64_t s_vblank0 = 0u;
            static uint32_t s_flips = 0u;
            static uint64_t s_lastFbp = 0u;
            ++s_shown;
            const uint64_t fbp = m_memory.gs().dispfb1 ^ (m_memory.gs().dispfb2 << 1);
            if (fbp != s_lastFbp)
            {
                ++s_flips;
                s_lastFbp = fbp;
            }
            const auto now = std::chrono::steady_clock::now();
            {
                // The number on the screen: a picture counts when it differs from the one shown before it. New = the game
                // changed the buffer it shows or, where it does not swap buffers (films, some menus), drew into it.
                static uint64_t s_realFbp = 0u, s_realSerial = 0u;
                static auto s_swap = now;
                static bool s_owed = false; // the game's own picture, after the one made in between
                if (s_pictureSerial != s_realSerial)
                {
                    s_realSerial = s_pictureSerial;
                    bool fresh = fbp != s_realFbp;
                    if (fresh)
                        s_swap = now;
                    else if (now - s_swap > std::chrono::milliseconds(300))
                        fresh = ps2xGsGpuPictureChanged();
                    s_realFbp = fbp;
                    s_owed = fresh && s_madeBetween;
                    if (fresh)
                        g_ps2xReal.fetch_add(1, std::memory_order_relaxed);
                }
                else if (s_owed)
                {
                    s_owed = false;
                    g_ps2xReal.fetch_add(1, std::memory_order_relaxed);
                }
            }
            const double secs = std::chrono::duration<double>(now - s_since).count();
            if (secs >= 5.0)
            {
                const uint64_t vblank = m_eeScheduler->currentVSyncTick();
                std::cerr << "[fps] shown=" << s_shown / secs << " vblank=" << (vblank - s_vblank0) / secs
                          << " flips=" << s_flips / secs << " between=" << s_betweenCount / secs << " picture=" << presentWidth << "x" << presentHeight << std::endl;
                s_since = now;
                s_shown = s_flips = s_betweenCount = 0u;
                s_vblank0 = vblank;
            }
        }
#else
        const Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
        DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
#endif
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        EndDrawing();

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }
    spu2Output.stop();

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}
