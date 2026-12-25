#include "../vu_worker.h"
#include "gs_dump_writer.h"
#include "ps2_live_ring.h"

#include "runtime/ps2_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "ps2x/host_intrin.h"
#elif defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__)) || defined(__EMSCRIPTEN__)
#include "ps2x/host_intrin.h"
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

// The live ring to the PCSX2 GS host exists on Windows and on POSIX hosts with a futex-like wait.
// WebAssembly (feasibility build) only has the null sink (PS2X_GS_NULL) for now.
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__)) || defined(__EMSCRIPTEN__)
#define PS2X_GS_LIVE_RING 1
#endif

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
// web/play_gs_host.cpp: starts the in-page GS host on the browser's main thread.
bool ps2xWebStartGsHost(ps2live::RingHeader *header);
double g_ps2RingWaitMs = 0.0; // time the game thread waited for room in the GS ring (EeScheduler report)
#endif

// ps2_runtime.cpp, frame-budget report (PS2X_NBA_FRAME_LOG): time the game blocked on a full ring.
extern uint64_t g_ps2StatRingWaitTicks;

namespace ps2_gsdump
{
    namespace
    {
        // PCSX2 GSDumpTypes: packet ids and transfer paths.
        constexpr uint8_t kTypeTransfer = 0u;
        constexpr uint8_t kTypeVSync = 1u;
        constexpr uint8_t kTypeReadFifo2 = 2u;
        constexpr uint8_t kTypeRegisters = 3u;
        // PS2Recomp live extension (GSDumpReplayer.cpp kLivePacketVif1): u32 size + VIF1 stream.
        constexpr uint8_t kTypeLiveVif1 = 0x10u;
        // u32 address + u32 value: VIF1 register write (kLivePacketVif1Reg).
        constexpr uint8_t kTypeLiveVif1Reg = 0x11u;
        constexpr uint8_t kPath2 = 1u;
        constexpr uint8_t kPath3 = 2u;
        constexpr uint8_t kPath1New = 3u;

        constexpr uint32_t kPrivRegsSize = 8192u;
        constexpr uint32_t kGsStateVersion = 9u; // GSState::STATE_VERSION in PCSX2 2.x

#pragma pack(push, 4)
        struct DumpHeader
        {
            uint32_t state_version;
            uint32_t state_size;
            uint32_t serial_offset;
            uint32_t serial_size;
            uint32_t crc;
            uint32_t screenshot_width;
            uint32_t screenshot_height;
            uint32_t screenshot_offset;
            uint32_t screenshot_size;
        };
#pragma pack(pop)

        // [livebatch] the host, idle-waiting for data, is woken once this many bytes are unread (VSync and ReadFIFO2
        // wake it at once). PS2X_GSLIVE_WAKE_BYTES=0: wake it for every packet, as before.
        uint64_t wakeBytes()
        {
            static const uint64_t s_bytes = []
            {
                const char *v = std::getenv("PS2X_GSLIVE_WAKE_BYTES");
                return v && v[0] ? std::strtoull(v, nullptr, 10) : 65536ull;
            }();
            return s_bytes;
        }

        // Game serial in the dump header; the live host also reads it (PCSX2 GameIndex fixes).
        std::string liveSerial()
        {
            const char *v = std::getenv("PS2X_LIVE_SERIAL");
            return (v && v[0]) ? std::string(v) : std::string("SLUS-21126");
        }

#if defined(_WIN32)
        // Live destination: the shared ring read by "pcsx2-gsrunner -live" (see ps2_live_ring.h).
        // Ring version 2: the ReadFIFO2 readback block follows the data area (ps2live::ringReadback).
        struct LiveRing
        {
            HANDLE mapping = nullptr;
            HANDLE dataEvent = nullptr;
            HANDLE spaceEvent = nullptr;
            HANDLE readbackEvent = nullptr;
            HANDLE hostProcess = nullptr;
            ps2live::RingHeader *header = nullptr;
            uint8_t *data = nullptr;
            uint64_t capacity = 0;
            std::wstring suffix = std::to_wstring(GetCurrentProcessId()); // this instance's ring names
            bool attached = false; // [handover] took over the ring (and window) of the game before

            // [handover] PS2X_LIVE_ATTACH=<suffix>: the ring of a game that left its window to this one. The host is
            // already there, waiting: only the producer side is redone (the counters go on where they were).
            bool attach(const char *existing)
            {
                suffix = std::filesystem::path(existing).wstring();
                mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ps2live::objectName(ps2live::kMappingName, suffix).c_str());
                if (!mapping)
                    return false;
                void *view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
                if (!view)
                    return false;
                header = static_cast<ps2live::RingHeader *>(view);
                if (header->magic != ps2live::kMagic || !header->handover)
                    return false;
                capacity = header->capacity;
                data = ps2live::ringData(header);
                dataEvent = OpenEventW(EVENT_ALL_ACCESS, FALSE, ps2live::objectName(ps2live::kDataEventName, suffix).c_str());
                spaceEvent = OpenEventW(EVENT_ALL_ACCESS, FALSE, ps2live::objectName(ps2live::kSpaceEventName, suffix).c_str());
                readbackEvent = OpenEventW(EVENT_ALL_ACCESS, FALSE, ps2live::objectName(ps2live::kReadbackEventName, suffix).c_str());
                if (!dataEvent || !spaceEvent || !readbackEvent)
                    return false;
                header->producerAlive = 1u;
                header->producerFlags = 1u;
                header->netStatus = 0u;
                header->producerPid = GetCurrentProcessId();
                MemoryBarrier();
                header->handover = 0u; // last: the host adopts this process
                SetEvent(dataEvent);
                attached = true;
                return true;
            }

            bool open()
            {
                if (const char *existing = std::getenv("PS2X_LIVE_ATTACH"); existing && *existing)
                {
                    if (attach(existing))
                        return true;
                    std::fprintf(stderr, "[gslive] could not take over ring %s, opening a new window\n", existing);
                    suffix = std::to_wstring(GetCurrentProcessId());
                }
                capacity = ps2live::kDefaultCapacity;
                const uint64_t total = ps2live::mappingSize(capacity);
                mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                             static_cast<DWORD>(total >> 32), static_cast<DWORD>(total), ps2live::objectName(ps2live::kMappingName, suffix).c_str());
                if (!mapping)
                    return false;
                void *view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
                if (!view)
                    return false;
                header = static_cast<ps2live::RingHeader *>(view);
                std::memset(header, 0, sizeof(*header));
                header->capacity = capacity;
                header->padAxes = 0x80808080u;
                header->version = ps2live::kVersion;
                header->producerAlive = 1u;
                header->producerFlags = 1u;
                header->producerPid = GetCurrentProcessId();
                data = ps2live::ringData(header);
                std::memset(ps2live::ringReadback(header), 0, sizeof(ps2live::RingReadback));
                dataEvent = CreateEventW(nullptr, FALSE, FALSE, ps2live::objectName(ps2live::kDataEventName, suffix).c_str());
                spaceEvent = CreateEventW(nullptr, FALSE, FALSE, ps2live::objectName(ps2live::kSpaceEventName, suffix).c_str());
                readbackEvent = CreateEventW(nullptr, FALSE, FALSE, ps2live::objectName(ps2live::kReadbackEventName, suffix).c_str());
                MemoryBarrier();
                header->magic = ps2live::kMagic; // last: the host checks it
                return dataEvent && spaceEvent && readbackEvent;
            }

            bool launchHost()
            {
                if (attached)
                    return true; // [handover] the host is the previous game's
                std::wstring exe = L"C:\\NBAStreetRecomp\\gshost\\pcsx2-gsrunner.exe";
                if (const char *custom = std::getenv("PS2X_GSHOST"))
                    exe = std::filesystem::path(custom).wstring();
                std::wstring args = L"-live -window -livering " + suffix;
                if (const char *extra = std::getenv("PS2X_GSHOST_ARGS"))
                    args += L" " + std::filesystem::path(extra).wstring();
                else
                    args += L" -renderer vulkan -ini nba_street.ini"; // quality settings next to the host (4K)
                // The host inherits this environment: it reads PS2X_LIVE_SERIAL (its GameIndex fixes),
                // PS2X_LIVE_TITLE (window title) and PS2X_HOST_WINDOW (client size, WxH) itself.
                if (!std::getenv("PS2X_LIVE_SERIAL"))
                    _putenv_s("PS2X_LIVE_SERIAL", liveSerial().c_str());
                std::wstring cmdline = L"\"" + exe + L"\" " + args;
                STARTUPINFOW si{};
                si.cb = sizeof(si);
                PROCESS_INFORMATION pi{};
                const std::wstring dir = std::filesystem::path(exe).parent_path().wstring();
                // CREATE_NO_WINDOW: pcsx2-gsrunner is a console program; PS2X_GSHOST_CONSOLE=1 keeps its console.
                const char *console = std::getenv("PS2X_GSHOST_CONSOLE");
                const DWORD flags = (console && console[0] && console[0] != '0') ? 0u : CREATE_NO_WINDOW;
                if (!CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE, flags, nullptr, dir.c_str(), &si, &pi))
                {
                    std::fprintf(stderr, "[gslive] cannot start GS host (error %lu)\n", GetLastError());
                    return false;
                }
                CloseHandle(pi.hThread);
                hostProcess = pi.hProcess;
                hostPid = pi.dwProcessId;
                return true;
            }
            DWORD hostPid = 0;

            // [handover] the old game's side: the window is left to the next game (the host waits for it), and this
            // process ends at once.
            [[noreturn]] void leaveWindow()
            {
                header->handover = 1u;
                MemoryBarrier();
                SetEvent(dataEvent);
                std::fflush(stderr);
                std::_Exit(0);
            }

            bool hostGone() const
            {
                if (header && header->consumerQuit)
                    return true;
                return hostProcess && WaitForSingleObject(hostProcess, 0) == WAIT_OBJECT_0;
            }

            int64_t staged = -1; // [livebatch] end of the bytes copied but not yet published (-1: none)

            // Blocks while the ring is full (the host draws slower than the game produces). publish = false leaves the
            // bytes staged, so a packet's header and data reach the host with one writePos store ([livebatch]).
            bool write(const uint8_t *src, size_t size, bool publish = true)
            {
                while (size != 0u)
                {
                    const int64_t w = staged >= 0 ? staged : header->writePos;
                    const int64_t r = header->readPos;
                    const uint64_t used = static_cast<uint64_t>(w - r);
                    const uint64_t freeBytes = capacity - used;
                    if (freeBytes == 0u)
                    {
                        if (hostGone())
                            return false;
                        flush();
                        SetEvent(dataEvent);
                        const uint64_t waitStart = ps2xStatTicks();
                        header->producerWaiting = 1u;
                        MemoryBarrier();
                        if (header->readPos == r) // still full after announcing the wait
                            WaitForSingleObject(spaceEvent, 20);
                        header->producerWaiting = 0u;
                        g_ps2StatRingWaitTicks += ps2xStatTicks() - waitStart;
                        continue;
                    }
                    const uint64_t offset = static_cast<uint64_t>(w) % capacity;
                    const size_t chunk = static_cast<size_t>(std::min<uint64_t>({size, freeBytes, capacity - offset}));
                    std::memcpy(data + offset, src, chunk);
                    staged = w + static_cast<int64_t>(chunk);
                    src += chunk;
                    size -= chunk;
                }
                if (publish)
                    flush();
                return true;
            }

            void flush()
            {
                if (staged < 0)
                    return;
                MemoryBarrier();
                header->writePos = staged;
                staged = -1;
            }

            // Called after every packet: a kernel call each time is a measurable part of the game
            // thread's frame, so only wake the host when it is actually blocked on the event, and then
            // ([livebatch]) only once it has wakeBytes() to read, unless forced (VSync, ReadFIFO2).
            void signal(bool force)
            {
                MemoryBarrier(); // writePos store before the consumerWaiting load (pairs with the host)
                if (header->consumerFlags && !header->consumerWaiting)
                    return;
                if (!force && header->consumerFlags &&
                    static_cast<uint64_t>(header->writePos - header->readPos) < wakeBytes())
                    return;
                SetEvent(dataEvent);
            }

            // ReadFIFO2 replies (readFifoInto): the host copies the data, stores its size, bumps seq
            // and sets the readback event.
            static void fence() { MemoryBarrier(); }
            void wakeData() { SetEvent(dataEvent); }
            uint32_t readbackSeq() const
            {
                MemoryBarrier();
                return ps2live::ringReadback(header)->seq;
            }
            uint32_t readbackBytes() const { return ps2live::ringReadback(header)->bytes; }
            const uint8_t *readbackPtr() const { return ps2live::readbackData(header); }
            void waitReadback(uint32_t ms) { WaitForSingleObject(readbackEvent, ms); }
        };
#elif defined(__EMSCRIPTEN__)
        // Browser: the GS host is the page itself (web/play_gs_host.cpp, on the browser's main
        // thread), so the ring is plain memory of this module, shared with it. Same protocol and
        // write logic as the POSIX ring; the host never blocks, so it never needs the data event.
        struct LiveRing
        {
            ps2live::RingHeader *header = nullptr;
            ps2live::RingEvents *events = nullptr;
            uint8_t *data = nullptr;
            uint64_t capacity = 0;
            bool hostExited = false;
            int hostStatus = 0;

            bool open()
            {
                capacity = 64ull << 20; // the web build keeps memory small
                void *block = std::aligned_alloc(64, static_cast<size_t>(ps2live::mappingSize(capacity)));
                if (!block)
                    return false;
                header = static_cast<ps2live::RingHeader *>(block);
                std::memset(header, 0, sizeof(*header));
                header->capacity = capacity;
                header->padAxes = 0x80808080u;
                header->version = ps2live::kVersion;
                header->producerAlive = 1u;
                header->producerFlags = 1u;
                data = ps2live::ringData(header);
                events = ps2live::ringEvents(header);
                std::memset(events, 0, sizeof(*events));
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                header->magic = ps2live::kMagic;
                return true;
            }

            bool launchHost()
            {
                return ps2xWebStartGsHost(header);
            }

            bool hostGone() { return header && header->consumerQuit; }

            bool write(const uint8_t *src, size_t size, bool publish = true)
            {
                (void)publish; // every chunk is published: the page reads whole packets only
                while (size != 0u)
                {
                    // Atomics on both indices (see Available() in web/play_gs_host.cpp): the
                    // acquire on readPos keeps the host's reads of a block before it is overwritten.
                    const int64_t w = header->writePos;
                    const int64_t r = __atomic_load_n(&header->readPos, __ATOMIC_ACQUIRE);
                    const uint64_t freeBytes = capacity - static_cast<uint64_t>(w - r);
                    if (freeBytes == 0u)
                    {
                        if (hostGone())
                            return false;
                        const uint64_t waitStart = ps2xStatTicks();
                        const double waitStartMs = emscripten_get_now();
                        header->producerWaiting = 1u;
                        __atomic_thread_fence(__ATOMIC_SEQ_CST);
                        if (header->readPos == r)
                            ps2live::eventWait(&events->space, 20);
                        header->producerWaiting = 0u;
                        g_ps2StatRingWaitTicks += ps2xStatTicks() - waitStart;
                        g_ps2RingWaitMs += emscripten_get_now() - waitStartMs;
                        continue;
                    }
                    const uint64_t offset = static_cast<uint64_t>(w) % capacity;
                    const size_t chunk = static_cast<size_t>(std::min<uint64_t>({size, freeBytes, capacity - offset}));
                    std::memcpy(data + offset, src, chunk);
                    __atomic_store_n(&header->writePos, w + static_cast<int64_t>(chunk), __ATOMIC_RELEASE);
                    src += chunk;
                    size -= chunk;
                }
                return true;
            }

            void flush() {}
            void signal(bool) {} // the host polls once per browser frame
        };
#elif defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))
        // POSIX version of the live ring above: shm_open mapping, events as shared words
        // (ps2live::eventSet/eventWait), the host started with posix_spawn.
        struct LiveRing
        {
            int mappingFd = -1;
            pid_t hostPid = 0;
            int hostStatus = 0;
            bool hostExited = false;
            ps2live::RingHeader *header = nullptr;
            ps2live::RingEvents *events = nullptr;
            uint8_t *data = nullptr;
            uint64_t capacity = 0;
            std::string suffix = std::to_string(getpid()); // this instance's ring name
            std::string mappingName = ps2live::objectName(ps2live::kPosixMappingName, suffix);

            ~LiveRing()
            {
                if (mappingFd >= 0)
                    shm_unlink(mappingName.c_str());
            }

            bool open()
            {
                capacity = ps2live::kDefaultCapacity;
                const uint64_t total = ps2live::mappingSize(capacity);
                shm_unlink(mappingName.c_str()); // left over by a crashed instance with the same pid
                mappingFd = shm_open(mappingName.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
                if (mappingFd < 0)
                    return false;
                if (ftruncate(mappingFd, static_cast<off_t>(total)) != 0)
                    return false;
                void *view = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, mappingFd, 0);
                if (view == MAP_FAILED)
                    return false;
                header = static_cast<ps2live::RingHeader *>(view);
                std::memset(header, 0, sizeof(*header));
                header->capacity = capacity;
                header->padAxes = 0x80808080u;
                header->version = ps2live::kVersion;
                header->producerAlive = 1u;
                header->producerFlags = 1u;
                data = ps2live::ringData(header);
                events = ps2live::ringEvents(header);
                std::memset(events, 0, sizeof(*events));
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                header->magic = ps2live::kMagic;
                return true;
            }

            bool launchHost()
            {
                std::string exe;
                if (const char *custom = std::getenv("PS2X_GSHOST"))
                    exe = custom;
                else if (const char *home = std::getenv("HOME"))
                    exe = std::string(home) + "/NBAStreetRecomp/gshost/pcsx2-gsrunner";
                std::vector<std::string> args{exe, "-live", "-window", "-livering", suffix};
                const char *extra = std::getenv("PS2X_GSHOST_ARGS");
                std::string extraArgs = extra ? extra : "-ini nba_street.ini"; // quality settings next to the host
                size_t pos = 0;
                while (pos < extraArgs.size())
                {
                    const size_t start = extraArgs.find_first_not_of(' ', pos);
                    if (start == std::string::npos)
                        break;
                    const size_t end = extraArgs.find(' ', start);
                    args.push_back(extraArgs.substr(start, end == std::string::npos ? std::string::npos : end - start));
                    pos = end == std::string::npos ? extraArgs.size() : end;
                }
                std::vector<char *> argv;
                for (std::string &arg : args)
                    argv.push_back(arg.data());
                argv.push_back(nullptr);

                // The host reads PS2X_LIVE_SERIAL (its GameIndex fixes), PS2X_LIVE_TITLE and PS2X_HOST_WINDOW.
                setenv("PS2X_LIVE_SERIAL", liveSerial().c_str(), 0);

                posix_spawn_file_actions_t actions;
                posix_spawn_file_actions_init(&actions);
                const std::string dir = std::filesystem::path(exe).parent_path().string();
                posix_spawn_file_actions_addchdir_np(&actions, dir.c_str());
                const int error = posix_spawn(&hostPid, exe.c_str(), &actions, nullptr, argv.data(), environ);
                posix_spawn_file_actions_destroy(&actions);
                if (error != 0)
                {
                    std::fprintf(stderr, "[gslive] cannot start GS host %s (%s)\n", exe.c_str(), std::strerror(error));
                    hostPid = 0;
                    return false;
                }
                return true;
            }

            bool hostGone()
            {
                if (header && header->consumerQuit)
                    return true;
                if (hostPid != 0 && !hostExited && waitpid(hostPid, &hostStatus, WNOHANG) == hostPid)
                    hostExited = true;
                return hostExited;
            }

            int64_t staged = -1; // [livebatch] see the Windows version

            // Blocks while the ring is full (the host draws slower than the game produces).
            bool write(const uint8_t *src, size_t size, bool publish = true)
            {
                while (size != 0u)
                {
                    const int64_t w = staged >= 0 ? staged : header->writePos;
                    const int64_t r = header->readPos;
                    const uint64_t used = static_cast<uint64_t>(w - r);
                    const uint64_t freeBytes = capacity - used;
                    if (freeBytes == 0u)
                    {
                        if (hostGone())
                            return false;
                        flush();
                        ps2live::eventSet(&events->data);
                        const uint64_t waitStart = ps2xStatTicks();
                        header->producerWaiting = 1u;
                        __atomic_thread_fence(__ATOMIC_SEQ_CST);
                        if (header->readPos == r) // still full after announcing the wait
                            ps2live::eventWait(&events->space, 20);
                        header->producerWaiting = 0u;
                        g_ps2StatRingWaitTicks += ps2xStatTicks() - waitStart;
                        continue;
                    }
                    const uint64_t offset = static_cast<uint64_t>(w) % capacity;
                    const size_t chunk = static_cast<size_t>(std::min<uint64_t>({size, freeBytes, capacity - offset}));
                    std::memcpy(data + offset, src, chunk);
                    staged = w + static_cast<int64_t>(chunk);
                    src += chunk;
                    size -= chunk;
                }
                if (publish)
                    flush();
                return true;
            }

            void flush()
            {
                if (staged < 0)
                    return;
                __atomic_thread_fence(__ATOMIC_RELEASE);
                header->writePos = staged;
                staged = -1;
            }

            // See the Windows version: only wake the host when it is blocked on the data event, and has
            // wakeBytes() to read unless forced.
            void signal(bool force)
            {
                __atomic_thread_fence(__ATOMIC_SEQ_CST); // writePos store before the consumerWaiting load
                if (header->consumerFlags && !header->consumerWaiting)
                    return;
                if (!force && header->consumerFlags &&
                    static_cast<uint64_t>(header->writePos - header->readPos) < wakeBytes())
                    return;
                ps2live::eventSet(&events->data);
            }

            // ReadFIFO2 replies (readFifoInto), see the Windows version.
            static void fence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
            void wakeData() { ps2live::eventSet(&events->data); }
            uint32_t readbackSeq() const { return __atomic_load_n(&events->readbackSeq, __ATOMIC_ACQUIRE); }
            uint32_t readbackBytes() const { return events->readbackBytes; }
            const uint8_t *readbackPtr() const { return ps2live::readbackData(header); }
            void waitReadback(uint32_t ms) { ps2live::eventWait(&events->readback, ms); }
        };
#endif

        struct Writer
        {
            std::mutex mutex;
            FILE *file = nullptr;
#if defined(PS2X_GS_LIVE_RING)
            LiveRing live;
            bool liveActive = false;
            // PS2X_GS_NULL=1: the game streams to the GS host as usual (remote VU1, same packets,
            // copied out) but nothing draws them. Measures the game side alone.
            bool liveNull = false;
            std::vector<uint8_t> nullScratch;
            size_t nullPos = 0;
#endif
            bool headerWritten = false;
            bool finished = false;
            uint64_t bytes = 0;
            uint64_t maxBytes = 0;
            uint32_t frames = 0;
            uint32_t maxFrames = 0;
            std::vector<uint8_t> regs = std::vector<uint8_t>(kPrivRegsSize, 0u);

            // Remote VU: PATH3 arrives in DMA slices, but the host's GIF unit interleaves
            // PATH1/PATH2 with it, so PATH3 is only sent as whole GIF packets (up to EOP), the
            // granularity of real GIF arbitration.
            std::vector<uint8_t> path3Pending;
            size_t path3Parsed = 0;      // bytes of path3Pending already walked
            uint64_t path3TagQwLeft = 0; // payload qwords left in the current tag
            bool path3TagEop = false;

            bool enabled() const
            {
#if defined(PS2X_GS_LIVE_RING)
                if (liveActive)
                    return true;
#endif
                return file != nullptr;
            }

            void write(const void *data, size_t size, bool publish = true)
            {
                if (size == 0)
                    return;
#if defined(PS2X_GS_LIVE_RING)
                if (liveActive && liveNull)
                {
                    // Copy like the ring would, into a 4 MB circular scratch buffer.
                    const uint8_t *src = static_cast<const uint8_t *>(data);
                    size_t left = size;
                    while (left)
                    {
                        const size_t chunk = std::min(left, nullScratch.size() - nullPos);
                        std::memcpy(nullScratch.data() + nullPos, src, chunk);
                        nullPos = (nullPos + chunk) % nullScratch.size();
                        src += chunk;
                        left -= chunk;
                    }
                    bytes += size;
                    return;
                }
                if (liveActive)
                {
                    if (!live.write(static_cast<const uint8_t *>(data), size, publish))
                    {
#if defined(_WIN32)
                        DWORD exitCode = 0;
                        const bool exited = live.hostProcess && GetExitCodeProcess(live.hostProcess, &exitCode) && exitCode != STILL_ACTIVE;
                        std::fprintf(stderr, "[gslive] GS host closed (%s, exit code 0x%lX), exiting\n",
                                     exited ? "process ended" : "window closed", exited ? exitCode : 0ul);
                        std::fflush(stderr);
                        ExitProcess(0);
#else
                        const bool exited = live.hostExited;
                        const int status = live.hostStatus;
                        std::fprintf(stderr, "[gslive] GS host closed (%s, %s %d), exiting\n",
                                     exited ? "process ended" : "window closed",
                                     exited && WIFSIGNALED(status) ? "signal" : "exit code",
                                     !exited ? 0 : WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
                        std::fflush(stderr);
                        std::_Exit(0);
#endif
                    }
                    // PS2X_GS_DUMP with the live host: the dump gets the same stream.
                    if (file)
                        std::fwrite(data, 1, size, file);
                    bytes += size;
                    return;
                }
#endif
                if (!file)
                    return;
                std::fwrite(data, 1, size, file);
                bytes += size;
            }
            void writeByte(uint8_t value) { write(&value, 1); }
            void writeWord(uint32_t value) { write(&value, 4); }

            // force = false (GS transfers, VIF1 streams): the host is woken only once enough is queued ([livebatch]).
            void endPacket(bool force = true)
            {
#if defined(PS2X_GS_LIVE_RING)
                if (liveActive && !liveNull)
                {
                    live.flush();
                    live.signal(force);
                }
#endif
            }

            void close()
            {
                if (file)
                {
                    std::fclose(file);
                    file = nullptr;
                }
#if defined(PS2X_GS_LIVE_RING)
                if (liveActive)
                    return; // only the dump file ends, the live host keeps drawing
#endif
                finished = true;
            }

            // The header goes out with the first packet, carrying the privileged registers
            // as they are at that moment. There is no saved GS state: the dump starts with
            // the console's GS fresh (PCSX2's replayer is patched to accept that).
            void ensureHeader()
            {
                if (headerWritten || !enabled())
                    return;
                headerWritten = true;
                const std::string serial = liveSerial();
                const uint32_t serialSize = static_cast<uint32_t>(serial.size());
                writeWord(0xFFFFFFFFu);
                writeWord(static_cast<uint32_t>(sizeof(DumpHeader)) + serialSize);
                DumpHeader header{};
                header.state_version = kGsStateVersion;
                header.state_size = 0u;
                header.serial_offset = sizeof(DumpHeader);
                header.serial_size = serialSize;
                header.crc = 0u;
                header.screenshot_offset = header.serial_offset + serialSize;
                write(&header, sizeof(header));
                write(serial.data(), serialSize);
                write(regs.data(), regs.size());
            }

            bool usable()
            {
                if (finished || !enabled())
                    return false;
                if (file && maxBytes != 0u && bytes >= maxBytes)
                {
                    std::fprintf(stderr, "[gsdump] size limit reached, closing dump\n");
                    close();
                    return false;
                }
                ensureHeader();
                return true;
            }
        };

        Writer &writer()
        {
            static Writer w;
            static const bool s_initialized = []
            {
                Writer &init = w;
#if defined(PS2X_GS_LIVE_RING)
                const char *nullEnv = std::getenv("PS2X_GS_NULL");
                const char *liveEnv = std::getenv("PS2X_GS_LIVE");
                if (nullEnv && *nullEnv == '1')
                {
                    init.liveActive = true;
                    init.liveNull = true;
                    init.nullScratch.resize(4u << 20);
                    std::fprintf(stderr, "[gslive] null GS sink (PS2X_GS_NULL=1): nothing is drawn\n");
                }
                else if (liveEnv && *liveEnv == '1')
                {
                    if (init.live.open() && init.live.launchHost())
                    {
                        init.liveActive = true;
                        // [handover] the host read the stream's header from the game before: the stream goes on with packets
                        if (init.live.attached)
                            init.headerWritten = true;
                        std::fprintf(stderr, init.live.attached ? "[gslive] took over the previous game's window\n" : "[gslive] GS host started (PCSX2 renderer)\n");
#if defined(_WIN32)
                        // [handover] PS2X_LIVE_RING_FILE: the ring's name (and the host's pid), for the launcher
                        if (const char *ringFile = std::getenv("PS2X_LIVE_RING_FILE"); ringFile && *ringFile)
                        {
                            if (std::FILE *f = std::fopen(ringFile, "wb"))
                            {
                                std::fprintf(f, "%ls %lu\n", init.live.suffix.c_str(), static_cast<unsigned long>(init.live.hostPid));
                                std::fclose(f);
                            }
                        }
#endif
                    }
                    else
                    {
                        std::fprintf(stderr, "[gslive] live GS host unavailable, using the built-in renderer\n");
                    }
                }
#endif
                const char *path = std::getenv("PS2X_GS_DUMP");
                if (path && *path)
                {
                    init.file = std::fopen(path, "wb");
                    if (init.file)
                    {
                        std::setvbuf(init.file, nullptr, _IOFBF, 8u << 20);
                        std::fprintf(stderr, "[gsdump] writing %s\n", path);
                    }
                    else
                    {
                        std::fprintf(stderr, "[gsdump] cannot open %s\n", path);
                    }
                }
                if (const char *frames = std::getenv("PS2X_GS_DUMP_FRAMES"))
                    init.maxFrames = static_cast<uint32_t>(std::strtoul(frames, nullptr, 10));
                const char *maxMb = std::getenv("PS2X_GS_DUMP_MAX_MB");
                init.maxBytes = static_cast<uint64_t>(maxMb ? std::strtoull(maxMb, nullptr, 10) : 8192u) << 20u;
                return true;
            }();
            (void)s_initialized;
            return w;
        }

        void snapshotRegisters(Writer &w, const GSRegisters &r)
        {
            auto put = [&](uint32_t offset, uint64_t value) { std::memcpy(w.regs.data() + offset, &value, sizeof(value)); };
            put(0x0000u, r.pmode);
            put(0x0010u, r.smode1);
            put(0x0020u, r.smode2);
            put(0x0030u, r.srfsh);
            put(0x0040u, r.synch1);
            put(0x0050u, r.synch2);
            put(0x0060u, r.syncv);
            put(0x0070u, r.dispfb1);
            put(0x0080u, r.display1);
            put(0x0090u, r.dispfb2);
            put(0x00A0u, r.display2);
            put(0x00B0u, r.extbuf);
            put(0x00C0u, r.extdata);
            put(0x00D0u, r.extwrite);
            put(0x00E0u, r.bgcolor);
            put(0x1000u, r.csr.load(std::memory_order_relaxed));
            put(0x1010u, r.imr);
            put(0x1040u, r.busdir);
            put(0x1080u, r.siglblid);
        }
    }

    bool active()
    {
        Writer &w = writer();
        return w.enabled() && !w.finished;
    }

    bool liveActive()
    {
#if defined(PS2X_GS_LIVE_RING)
        return writer().liveActive;
#else
        return false;
#endif
    }

    bool hostMenuOpen()
    {
#if defined(PS2X_GS_LIVE_RING)
        Writer &w = writer();
        return w.liveActive && w.live.header && w.live.header->hostMenuOpen != 0u;
#else
        return false;
#endif
    }

    void setNetStatus(uint32_t status)
    {
#if defined(PS2X_GS_LIVE_RING)
        Writer &w = writer();
        if (w.liveActive && w.live.header)
            w.live.header->netStatus = status;
#else
        (void)status;
#endif
    }
    bool inputFocused()
    {
#if defined(_WIN32)
        // PS2X_BACKGROUND_INPUT=1: the controller also drives this instance when it is not in front.
        static const bool s_background = []
        {
            const char *value = std::getenv("PS2X_BACKGROUND_INPUT");
            return value && *value && *value != '0';
        }();
        Writer &w = writer();
        if (s_background || !w.liveActive || !w.live.hostProcess)
            return true;
        // Throttled: called for every pad read.
        static ULONGLONG s_lastCheck = 0;
        static bool s_focused = true;
        const ULONGLONG now = GetTickCount64();
        if (now - s_lastCheck >= 50)
        {
            s_lastCheck = now;
            DWORD pid = 0;
            if (HWND foreground = GetForegroundWindow())
                GetWindowThreadProcessId(foreground, &pid);
            s_focused = pid == GetProcessId(w.live.hostProcess) || pid == GetCurrentProcessId();
        }
        return s_focused;
#else
        return true;
#endif
    }

    bool remotePad(uint32_t &buttons, uint32_t &axes)
    {
#if defined(PS2X_GS_LIVE_RING)
        Writer &w = writer();
        if (!w.liveActive || !w.live.header)
            return false;
        buttons = w.live.header->padButtons;
        axes = w.live.header->padAxes;
        return true;
#else
        (void)buttons;
        (void)axes;
        return false;
#endif
    }

    bool liveFps60Requested(bool current)
    {
#if defined(PS2X_GS_LIVE_RING)
        Writer &w = writer();
        if (!w.liveActive || !w.live.header)
            return current;
        ps2live::RingHeader *h = w.live.header;
        const uint32_t req = h->fps60Request; // 1 = 30 fps, 2 = 60 fps, written by the host's options menu
        if (req == 1u || req == 2u)
        {
            h->fps60Request = 0u; // consumed: the host sees the result through gameFps60
            std::fprintf(stderr, "[fps60] host menu: %s\n", req == 2u ? "60 fps" : "30 fps");
            return req == 2u;
        }
#endif
        return current;
    }

    void publishLiveFps60(bool on)
    {
#if defined(PS2X_GS_LIVE_RING)
        Writer &w = writer();
        if (w.liveActive && w.live.header)
            w.live.header->gameFps60 = on ? 2u : 1u;
#else
        (void)on;
#endif
    }

    namespace
    {
        void writeTransferLocked(Writer &w, int path, const uint8_t *data, uint32_t size)
        {
            uint8_t head[6] = {kTypeTransfer, path == 1 ? kPath1New : (path == 2 ? kPath2 : kPath3)};
            std::memcpy(head + 2, &size, 4);
            w.write(head, sizeof(head), false); // [livebatch] header and data published together
            w.write(data, size, false);
            w.endPacket(false);
        }

        // Appends PATH3 data and sends every GIF packet completed so far (see Writer::path3Pending).
        // True when data is a run of whole GIF packets ending with an EOP tag's last qword.
        bool endsWithCompletePacket(const uint8_t *data, size_t size)
        {
            size_t pos = 0;
            bool lastEop = false;
            while (pos + 16u <= size)
            {
                uint64_t tagLo = 0;
                std::memcpy(&tagLo, data + pos, sizeof(tagLo));
                const uint64_t nloop = tagLo & 0x7FFFu;
                const uint32_t flg = static_cast<uint32_t>((tagLo >> 58) & 3u);
                uint64_t nreg = (tagLo >> 60) & 0xFu;
                if (nreg == 0)
                    nreg = 16;
                lastEop = ((tagLo >> 15) & 1u) != 0u;
                pos += 16u + static_cast<size_t>(16u * (flg == 0u ? nloop * nreg : (flg == 1u ? (nloop * nreg + 1u) / 2u : nloop)));
            }
            return pos == size && lastEop;
        }

        void queuePath3Locked(Writer &w, const uint8_t *data, uint32_t size)
        {
            // Common case: nothing pending and the slice is made of whole packets -> send it
            // straight from the caller's buffer instead of copying it through path3Pending.
            if (w.path3Pending.empty() && w.path3TagQwLeft == 0 && endsWithCompletePacket(data, size))
            {
                writeTransferLocked(w, 3, data, size);
                return;
            }
            w.path3Pending.insert(w.path3Pending.end(), data, data + size);
            std::vector<uint8_t> &buf = w.path3Pending;
            size_t sendUpTo = 0;
            size_t lastTagBoundary = 0;
            while (w.path3Parsed + 16u <= buf.size())
            {
                if (w.path3TagQwLeft == 0)
                {
                    lastTagBoundary = w.path3Parsed;
                    uint64_t tagLo = 0;
                    std::memcpy(&tagLo, buf.data() + w.path3Parsed, sizeof(tagLo));
                    const uint64_t nloop = tagLo & 0x7FFFu;
                    const bool eop = ((tagLo >> 15) & 1u) != 0u;
                    const uint32_t flg = static_cast<uint32_t>((tagLo >> 58) & 3u);
                    uint64_t nreg = (tagLo >> 60) & 0xFu;
                    if (nreg == 0)
                        nreg = 16;
                    w.path3Parsed += 16u;
                    w.path3TagQwLeft = flg == 0u ? nloop * nreg : (flg == 1u ? (nloop * nreg + 1u) / 2u : nloop);
                    w.path3TagEop = eop;
                }
                else
                {
                    const uint64_t availQw = (buf.size() - w.path3Parsed) / 16u;
                    const uint64_t takeQw = std::min(availQw, w.path3TagQwLeft);
                    w.path3Parsed += static_cast<size_t>(takeQw * 16u);
                    w.path3TagQwLeft -= takeQw;
                }
                if (w.path3TagQwLeft == 0 && w.path3TagEop)
                {
                    sendUpTo = w.path3Parsed;
                    w.path3TagEop = false;
                }
            }
            if (w.path3TagQwLeft == 0)
                lastTagBoundary = w.path3Parsed;
            // A long packet (a texture chain with one EOP at the end) is sent at its last complete
            // tag once it gets large: the host's GIF path buffers are 9 MB.
            constexpr size_t kMaxPending = 6u * 1024u * 1024u;
            if (sendUpTo == 0 && buf.size() >= kMaxPending && lastTagBoundary > 0)
                sendUpTo = lastTagBoundary;
            if (sendUpTo == 0)
                return;
            writeTransferLocked(w, 3, buf.data(), static_cast<uint32_t>(sendUpTo));
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(sendUpTo));
            w.path3Parsed -= sendUpTo;
        }
    }

    void transfer(int path, const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return;
        Writer &w = writer();
        std::lock_guard<std::mutex> lock(w.mutex);
        if (!w.usable())
            return;
        const uint32_t size = sizeBytes & ~15u;
        static const bool assemblePath3 = []
        {
            const char *env = std::getenv("PS2X_PATH3_ASSEMBLE");
            return !(env && env[0] == '0');
        }();
        if (path == 3 && assemblePath3 && remoteVu())
        {
            queuePath3Locked(w, data, size);
            return;
        }
        writeTransferLocked(w, path, data, size);
    }

    void writeRegister(uint8_t reg, uint64_t value)
    {
        // GIFtag: NLOOP=1, EOP=1, FLG=PACKED, NREG=1, REGS=A+D (0xE).
        uint8_t packet[32] = {};
        const uint64_t tagLo = 1ull | (1ull << 15) | (1ull << 60);
        const uint64_t tagHi = 0xEull;
        const uint64_t adHi = reg;
        std::memcpy(packet + 0, &tagLo, 8);
        std::memcpy(packet + 8, &tagHi, 8);
        std::memcpy(packet + 16, &value, 8);
        std::memcpy(packet + 24, &adHi, 8);
        // A complete packet of its own: never merged into a PATH3 packet still being assembled.
        Writer &w = writer();
        std::lock_guard<std::mutex> lock(w.mutex);
        if (!w.usable())
            return;
        writeTransferLocked(w, 3, packet, sizeof(packet));
    }

    void readFifo(uint32_t qwc)
    {
        if (qwc == 0u)
            return;
        Writer &w = writer();
        std::lock_guard<std::mutex> lock(w.mutex);
        if (!w.usable())
            return;
        w.writeByte(kTypeReadFifo2);
        w.writeWord(qwc);
        w.endPacket();
    }

    bool readFifoInto(uint8_t *dst, uint32_t bytes)
    {
        const uint32_t qwc = bytes / 16u;
        if (!dst || qwc == 0u || !active())
            return false;
        // PS2X_GSLIVE_READBACK=0: the host finishes the transfer, the runtime keeps its own bytes.
        static const bool s_readback = []
        {
            const char *env = std::getenv("PS2X_GSLIVE_READBACK");
            return !(env && env[0] == '0');
        }();
        if (!s_readback)
        {
            readFifo(qwc);
            return false;
        }
#if defined(PS2X_GS_LIVE_RING) && !defined(__EMSCRIPTEN__) // the browser host does not answer (yet)
        Writer &w = writer();
        uint32_t seq0 = 0;
        {
            std::lock_guard<std::mutex> lock(w.mutex);
            if (!w.usable())
                return false;
            const bool waitHost = w.liveActive && !w.liveNull && w.live.header;
            if (waitHost)
                seq0 = w.live.readbackSeq();
            w.writeByte(kTypeReadFifo2);
            w.writeWord(qwc);
            w.endPacket();
            if (!waitHost)
                return false;
            w.live.wakeData(); // the host may be idle-waiting with an old wake-up consumed
        }
        // The host answers once it has drawn everything queued before this packet (usually within a frame).
        // PS2X_GSLIVE_READBACK_MS bounds the wait; on timeout the runtime's bytes stay.
        static const uint32_t s_timeoutMs = []
        {
            const char *env = std::getenv("PS2X_GSLIVE_READBACK_MS");
            return env && env[0] ? static_cast<uint32_t>(std::strtoul(env, nullptr, 10)) : 3000u;
        }();
        const auto t0 = std::chrono::steady_clock::now();
        while (w.live.readbackSeq() == seq0)
        {
            if (w.live.hostGone() || std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(s_timeoutMs))
            {
                std::fprintf(stderr, "[gslive] readback of %u bytes: no answer from the GS host, keeping the runtime's data\n", bytes);
                return false;
            }
            w.live.waitReadback(20);
        }
        LiveRing::fence(); // seq before the data
        const uint32_t got = std::min<uint32_t>({bytes, w.live.readbackBytes(), static_cast<uint32_t>(ps2live::kReadbackCapacity)});
        std::memcpy(dst, w.live.readbackPtr(), got);
        static uint32_t s_logged = 0;
        if (s_logged++ < 8u)
            std::fprintf(stderr, "[gslive] readback %u bytes from the GS host in %.1f ms\n", got,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return got == bytes;
#else
        readFifo(qwc);
        return false;
#endif
    }

    bool remoteVu()
    {
        if (ps2xvu::active())
            return !ps2xvu::onWorker(); // vu_worker.h: the "host" is a thread of this process
#if defined(PS2X_GS_LIVE_RING)
        static const bool enabled = []
        {
            const char *env = std::getenv("PS2X_REMOTE_VU");
            return !(env && env[0] == '0');
        }();
        return enabled && writer().liveActive;
#else
        return false;
#endif
    }

    void vif1(const uint8_t *data, uint32_t sizeBytes)
    {
        if (ps2xvu::queueing())
        {
            const Span span{data, sizeBytes};
            ps2xvu::vif1(&span, 1u);
            return;
        }
        sizeBytes &= ~3u;
        if (!data || sizeBytes == 0u || !remoteVu())
            return;
        Writer &w = writer();
        std::lock_guard<std::mutex> lock(w.mutex);
        if (!w.usable())
            return;
        uint8_t head[5] = {kTypeLiveVif1};
        std::memcpy(head + 1, &sizeBytes, 4);
        w.write(head, sizeof(head), false); // [livebatch] published with the data by endPacket
        w.write(data, sizeBytes, false);
        w.endPacket(false);
    }

    void vif1(const Span *spans, size_t count)
    {
        if (ps2xvu::queueing())
        {
            ps2xvu::vif1(spans, count);
            return;
        }
        uint64_t total = 0;
        for (size_t i = 0; i < count; ++i)
            total += spans[i].size;
        // As vif1(data, size): whole words only
        uint32_t sizeBytes = static_cast<uint32_t>(std::min<uint64_t>(total, 0xFFFFFFFFull)) & ~3u;
        if (sizeBytes == 0u || !remoteVu())
            return;
        Writer &w = writer();
        std::lock_guard<std::mutex> lock(w.mutex);
        if (!w.usable())
            return;
        uint8_t head[5] = {kTypeLiveVif1};
        std::memcpy(head + 1, &sizeBytes, 4);
        w.write(head, sizeof(head), false); // [livebatch] published with the data by endPacket
        for (size_t i = 0; i < count && sizeBytes != 0u; ++i)
        {
            const uint32_t take = std::min(spans[i].size, sizeBytes);
            if (take != 0u)
                w.write(spans[i].data, take, false);
            sizeBytes -= take;
        }
        w.endPacket(false);
    }

    void vif1Register(uint32_t address, uint32_t value)
    {
        if (ps2xvu::queueing())
        {
            if (address == 0x10003C10u && (value & 1u))
                ps2xvu::vif1Reset();
            return;
        }
        if (!remoteVu())
            return;
        Writer &w = writer();
        std::lock_guard<std::mutex> lock(w.mutex);
        if (!w.usable())
            return;
        w.writeByte(kTypeLiveVif1Reg);
        w.writeWord(address);
        w.writeWord(value);
        w.endPacket();
    }

    void vsync(const GSRegisters &regs, int field)
    {
        Writer &w = writer();
        std::lock_guard<std::mutex> lock(w.mutex);
        snapshotRegisters(w, regs);
        if (!w.usable())
            return;
        w.writeByte(kTypeRegisters);
        w.write(w.regs.data(), w.regs.size());
        w.writeByte(kTypeVSync);
        w.writeByte(static_cast<uint8_t>(field & 1));
        w.endPacket();
#if defined(PS2X_GS_LIVE_RING) && defined(_WIN32)
        // [handover] PS2X_HANDOVER_FILE appears: the launcher starts another game in this window (an online match
        // accepted while playing). Here, under the writer's lock and right after a VSync, the stream is between packets.
        static const char *s_handover = [] { const char *v = std::getenv("PS2X_HANDOVER_FILE"); return (v && *v) ? v : nullptr; }();
        if (s_handover && w.liveActive && w.live.header && (w.frames % 10u) == 0u)
        {
            std::error_code ec;
            if (std::filesystem::exists(s_handover, ec))
            {
                std::filesystem::remove(s_handover, ec);
                std::fprintf(stderr, "[gslive] leaving the window to the next game at frame %u\n", w.frames);
                w.live.leaveWindow();
            }
        }
#endif
        if (w.file && w.frames % 600u == 0u)
            std::fflush(w.file);
        ++w.frames;
        if (w.file && w.maxFrames != 0u && w.frames >= w.maxFrames)
        {
            std::fprintf(stderr, "[gsdump] %u frames written, closing dump (%.1f MB)\n", w.frames,
                         static_cast<double>(w.bytes) / (1024.0 * 1024.0));
            w.close();
        }
    }
}
