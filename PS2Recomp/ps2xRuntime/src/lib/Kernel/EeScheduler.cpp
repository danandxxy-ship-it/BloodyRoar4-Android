#include "../vu_worker.h"
#include "runtime/ee_scheduler.h"
#include <atomic>
// ps2_crash_handler.cpp: pc field of the guest thread being executed, for PS2X_PROFILE's guest pc samples.
extern std::atomic<const uint32_t *> g_ps2ProfGuestPc;

#include "ps2_log.h"
#include "ps2_runtime_macros.h"
#include "ps2_interpreter.h"
#include "../gs/gs_dump_writer.h"

#include <algorithm>
#include <unordered_map>
#include <array>
#include <vector>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "ps2x/host_intrin.h"
#include <cassert>
#include <iostream>
#include <cstring>
#include <limits>
#include <sstream>
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif
#include <stdexcept>
#include "Net/NetPlay.h"

#if defined(__ANDROID__)
static std::atomic<uint64_t> g_fastUntil{0};  // checkpointDue
static uint64_t g_accountedCycle = 0;         // accountCycles
#endif

namespace
{
    // [det] PS2X_DETERMINISTIC=1 (online play): emulated time is a function of the game's own work only -- never of
    // the host's clock, which differs from one machine and one run to the next. Lockstep needs two machines to run the
    // same frames identically. The host clock still holds the game back (pacing) so it never runs faster than a PS2,
    // but it no longer decides how many cycles pass: the three places that let it are switched (see "[det]" below).
    bool eeDeterministic()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2X_DETERMINISTIC"); return e && *e == '1'; }();
        return s_on;
    }

    // [det] What one RotateThreadReadyQueue costs in emulated time: threads that only yield to each other (the movie
    // loop) then reach the next event by their own work. ~14 us.
    constexpr uint32_t kDetYieldCycles = 4096u;

    // [det] The longest step emulated time takes at once in a wait (an idle yield, a registered wait loop): 1 ms, so
    // interrupts and the threads they wake (the sound streamer) still run between steps. PS2X_DET_IDLE_STEP_US=0: no
    // steps (a yield costs kDetYieldCycles, wait loops just run).
    uint64_t detIdleStep()
    {
        static const uint64_t s_step = []
        {
            const char *env = std::getenv("PS2X_DET_IDLE_STEP_US");
            return (env && *env ? std::strtoull(env, nullptr, 10) : 1000ull) * 294912ull / 1000ull;
        }();
        return s_step;
    }

    // [det] PS2X_DETHASH=N: a hash of all of EE RAM every N vblanks, and the EE cycle it happened at -- the test that
    // two runs (or two machines online) are the same game: "[dethash] vsync V cycle C h=H". PS2X_DETDUMP=V adds one hash
    // per MB at that vblank ("[detmb] V mm H"), to find WHERE two runs differ. At the vblank, not in game code, so it
    // also covers the movies and loading screens, where the game reads no pad and calls no sceGsSyncV.
    uint64_t detFnv64(const uint8_t *p, size_t n)
    {
        uint64_t h = 1469598103934665603ull;
        const uint64_t *w = reinterpret_cast<const uint64_t *>(p);
        for (size_t i = 0; i < n / 8u; ++i)
            h = (h ^ w[i]) * 1099511628211ull;
        return h;
    }
    void detHashVsync(const uint8_t *rdram, uint64_t vsync, uint64_t cycle)
    {
        static const long s_every = [] { const char *e = std::getenv("PS2X_DETHASH"); return (e && *e) ? std::atol(e) : 0l; }();
        static const long long s_dumpAt = [] { const char *e = std::getenv("PS2X_DETDUMP"); return (e && *e) ? std::atoll(e) : -1ll; }();
        // PS2X_DETCYCLES=1: the EE cycle at every vblank, no hash -- cheap enough not to change the timing it looks
        // for: the first vblank where two runs' cycles differ is the frame they took different paths in
        static const bool s_cycles = [] { const char *e = std::getenv("PS2X_DETCYCLES"); return e && *e == '1'; }();
        if (s_cycles)
            std::fprintf(stderr, "[detcyc] %llu %llu\n", static_cast<unsigned long long>(vsync), static_cast<unsigned long long>(cycle));
        if (s_every <= 0 || rdram == nullptr || (vsync % static_cast<uint64_t>(s_every)) != 0u)
            return;
        std::fprintf(stderr, "[dethash] vsync %llu cycle %llu h=%016llx\n", static_cast<unsigned long long>(vsync),
                     static_cast<unsigned long long>(cycle), static_cast<unsigned long long>(detFnv64(rdram, PS2_RAM_SIZE)));
        if (static_cast<long long>(vsync) == s_dumpAt)
        {
            for (uint32_t mb = 0; mb < PS2_RAM_SIZE / 0x100000u; ++mb)
                std::fprintf(stderr, "[detmb] %llu %02x %016llx\n", static_cast<unsigned long long>(vsync), mb,
                             static_cast<unsigned long long>(detFnv64(rdram + mb * 0x100000u, 0x100000u)));
            // PS2X_DETDUMPDIR=<dir>: and the RAM itself, <dir>/ram_<vsync>.bin, to diff two runs byte by byte
            if (const char *dir = std::getenv("PS2X_DETDUMPDIR"); dir && *dir)
            {
                const std::string path = std::string(dir) + "/ram_" + std::to_string(vsync) + ".bin";
                if (std::FILE *f = std::fopen(path.c_str(), "wb"))
                {
                    std::fwrite(rdram, 1, PS2_RAM_SIZE, f);
                    std::fclose(f);
                }
            }
        }
    }

    void invalidateThreadCache(); // EeScheduler::thread() cache, see below

    // GuestInvocation::tag high word marking "low word = caller thread id" (same value in MPEG.cpp).
    constexpr uint64_t kInvocationCallerTag = 0x43414C4Cu; // 'CALL'

    // Where the scheduler thread's time goes (PS2X_SCHED_STATS=1): waiting for an event whose
    // EE cycle was reached before its wall-clock time ("pacing"), idle with no runnable thread.
    struct SchedStats
    {
        uint64_t pacingWaits = 0, idleWaits = 0;
        int64_t pacingNs = 0, idleNs = 0;
        uint64_t pacingByType[16] = {};
    };
    SchedStats g_schedStats;

    void reportSchedStats()
    {
        static const bool enabled = [] { const char *e = std::getenv("PS2X_SCHED_STATS"); return e && *e == '1'; }();
        if (!enabled)
            return;
        static auto s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last < std::chrono::seconds(5))
            return;
        const double window = std::chrono::duration<double>(now - s_last).count();
        std::fprintf(stderr, "[sched:time] pacing=%.0f%% (%llu waits) idle=%.0f%% (%llu waits) pacingByType:",
                     100.0 * g_schedStats.pacingNs * 1e-9 / window, static_cast<unsigned long long>(g_schedStats.pacingWaits),
                     100.0 * g_schedStats.idleNs * 1e-9 / window, static_cast<unsigned long long>(g_schedStats.idleWaits));
        for (int i = 0; i < 16; ++i)
            if (g_schedStats.pacingByType[i])
                std::fprintf(stderr, " t%d=%llu", i, static_cast<unsigned long long>(g_schedStats.pacingByType[i]));
        std::fprintf(stderr, "\n");
        g_schedStats = SchedStats{};
        s_last = now;
    }

    struct ResumeRecord
    {
        int thread;
        uint32_t depth;
        uint32_t pc;
        uint32_t sp;
        uint32_t ra;
    };
    std::array<ResumeRecord, 48> g_resumeRing{};
    size_t g_resumeRingNext = 0;

    std::string formatResumeRing()
    {
        std::ostringstream out;
        out << std::hex;
        for (size_t i = 0; i < g_resumeRing.size(); ++i)
        {
            const ResumeRecord &r = g_resumeRing[(g_resumeRingNext + i) % g_resumeRing.size()];
            out << "\n   t" << std::dec << r.thread << "/" << r.depth << std::hex << " pc=" << r.pc << " sp=" << r.sp << " ra=" << r.ra;
        }
        return out.str();
    }

    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    constexpr auto kVBlankPeriod = std::chrono::microseconds(16667);
    constexpr auto kVBlankDuration = std::chrono::microseconds(500);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    constexpr uint64_t kVBlankPeriodCycles = microsecondsToEeCycles(16667u);

    // A game picture that takes slightly longer than a vblank misses it and waits for the next: 17 ms of work became
    // 33 ms on the screen. Instead the vblank waits (0.5 ms at a time) for a game still working, up to
    // PS2X_VBLANK_HOLD_US (0 = off). Work that does not fit there either gets its vblanks at the usual pace, and after
    // four of those in a row (loading) nothing is held until a picture is on time again. Sound runs on emulated time,
    // which this does not change.
    constexpr uint64_t kVBlankHoldStepUs = 500u;
    bool g_frameDone = true; // the game reached its wait loop since the last vblank
    bool holdVBlank(std::chrono::steady_clock::time_point &deadline)
    {
        static const int64_t s_max = [] { const char *e = std::getenv("PS2X_VBLANK_HOLD_US");
#if defined(__ANDROID__)
            return e ? std::atoll(e) : 7000ll;
#else
            return e ? std::atoll(e) : 0ll;
#endif
        }();
        static int64_t s_held = 0;
        static int s_misses = 0;
        static uint32_t s_vblanks = 0u, s_late = 0u, s_missed = 0u;
        if (!g_frameDone && s_misses < 4 && s_held + static_cast<int64_t>(kVBlankHoldStepUs) <= s_max)
        {
            s_held += kVBlankHoldStepUs;
            return true;
        }
        if (g_frameDone)
            s_misses = 0;
        else
        {
            ++s_misses;
            ++s_missed;
            deadline -= std::chrono::microseconds(s_held); // the next one comes when it would have
        }
        s_late += g_frameDone && s_held > 0;
        s_held = 0;
        g_frameDone = false;
        if (++s_vblanks == 300u)
        {
            std::fprintf(stderr, "[vblank] of 300: waited for the game %u, missed %u\n", s_late, s_missed);
            s_vblanks = s_late = s_missed = 0u;
        }
        return false;
    }
    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

EeScheduler::~EeScheduler()
{
    requestStop();
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    invalidateThreadCache();
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_delayedInvocations.clear();
    m_nextDelayedInvocationId = 1u;
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    // Invocation pseudo-threads must not be -1 (or 0): games use those as the "no owner"
    // sentinel of recursive locks keyed by GetThreadId (NBA Street V3's 0x5312e8 lock let a
    // callback on pseudo-thread -1 enter without taking the semaphore -> random deadlocks).
    m_nextInvocationThreadId = -100;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
#if defined(__EMSCRIPTEN__)
    m_accountedCycle = 0u;
    disarmFastCheckpoints();
#elif defined(__ANDROID__)
    g_accountedCycle = 0u;
    g_fastUntil.store(0u);
#endif
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    scheduleEvent(m_eeCycle + kVBlankPeriodCycles,
                  std::chrono::steady_clock::now() + kVBlankPeriod,
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot();
}

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            // A callback tagged with its caller waits for a moment when no thread is ready (see below), but threads
            // that wait by yielding to each other are always ready: Bloody Roar 4's waited for its RPC callbacks
            // (0x21c660) for seconds, spinning through the scheduler. On a PS2 the callback comes as an interrupt,
            // whatever is ready; a yield is a safe point to run it (the yielding thread is inside a syscall).
            // PS2X_YIELD_CALLBACKS=0: the old order.
            static const bool s_yieldCallbacks = [] { const char *e = std::getenv("PS2X_YIELD_CALLBACKS"); return !(e && *e == '0'); }();
            const bool serveInvocation = s_yieldCallbacks && m_yieldServesInvocation && !m_pendingInvocations.empty();
            m_yieldServesInvocation = false;
            GuestThread *next = serveInvocation ? nullptr : selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                copyMainContextToRuntime();
                publishIdleDebugContext();
                publishSnapshot();
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                owner->invocations.push_back(std::move(invocation));
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        g_ps2ProfGuestPc.store(&context.pc, std::memory_order_relaxed); // sampling profiler: guest pc
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        publishDebugContext(context);

        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                continue;
            }
            makeDormant(*running);
            m_currentThreadId = 0;
            copyMainContextToRuntime();
            publishIdleDebugContext();
            publishSnapshot();
            continue;
        }

        // Interrupts wait while the thread has them disabled (DI ... EI). Bloody Roar 4's GIF/VIF1 queue (0x29cdd0) is
        // shared between the main thread and the DMA/vblank handlers: a handler let in between its DI and EI broke the
        // queue, and the game waited at 0x29daf8 for ever. The limit (~0.2 s of guest time) is only a safety net.
        static uint64_t s_heldSince = 0;
        bool held = false;
        if (!m_pendingInvocations.empty() && running->invocations.empty() && (context.cop0_status & 0x10000u) == 0u)
        {
            if (s_heldSince == 0u)
                s_heldSince = m_eeCycle + 1u;
            held = m_eeCycle - (s_heldSince - 1u) < 60000000u;
            static int s_heldLogs = 0;
            if (!held && s_heldLogs < 20)
            {
                ++s_heldLogs;
                std::cerr << "[sched] interrupts disabled for too long at pc " << std::hex << context.pc << std::dec << std::endl;
            }
        }
        else
        {
            s_heldSince = 0;
        }
        if (!m_pendingInvocations.empty() && running->invocations.empty() && !held)
        {
            // Interrupt-style invocations preempt the running thread. A callback tagged with
            // its caller (run synchronously inside a syscall on real hardware) must not: it
            // would run in the middle of whatever this thread is doing (e.g. inside a lock
            // it holds). Those wait for a pseudo-thread when no thread is ready.
            auto it = std::find_if(m_pendingInvocations.begin(), m_pendingInvocations.end(),
                                   [](const GuestInvocation &pending)
                                   { return !(pending.kind == GuestInvocationKind::RpcCallback &&
                                              (pending.tag >> 32) == kInvocationCallerTag); });
            if (it != m_pendingInvocations.end())
            {
                GuestInvocation invocation = std::move(*it);
                m_pendingInvocations.erase(it);
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                running->invocations.push_back(std::move(invocation));
                continue;
            }
        }

        PS2Runtime::RecompiledFunction function = nullptr;
        if (m_runtime.hasFunction(context.pc))
        {
            function = m_runtime.lookupFunction(context.pc);
        }
        else if (ps2_interpreter::canInterpret(context.pc))
        {
            // No recompiled code here (analysis gap, or code built in RAM at run time):
            // interpret until control is back on a recompiled function.
            function = &ps2_interpreter::interpretGuest;
        }
        else
        {
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                std::fprintf(stderr, "[sched] thread %d stopped: no code at pc=0x%X (ra=0x%X sp=0x%X) history=%s\n", running->id, context.pc,
                             static_cast<uint32_t>(_mm_cvtsi128_si32(context.r[31])), static_cast<uint32_t>(_mm_cvtsi128_si32(context.r[29])),
                             ps2DispatchHistoryText());
                std::fprintf(stderr, "[sched] recent resumes:%s\n", formatResumeRing().c_str());
                if (const char *path = std::getenv("PS2X_IOP_RAM_DUMP"))
                {
                    if (FILE *file = std::fopen((std::string(path) + ".stop.ee").c_str(), "wb"))
                    {
                        std::fwrite(m_rdram, 1, PS2_RAM_SIZE, file);
                        std::fclose(file);
                    }
                }
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }

        if (checkpointDue(kGuestDispatchCycles))
        {
            continue;
        }

        // VU0 vf0 is hardwired to (0, 0, 0, 1). Thread and handler contexts start zeroed
        // (R5900Context{}), which made code using vf0w as the constant 1.0 (VDIV Q, vf0w, x for
        // reciprocals, homogeneous coordinates...) produce zeros outside the main thread.
        context.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        {
            // Ring of recent resumes (thread, invocation depth, pc, sp, ra), printed when a
            // thread dies, to find a context restored with a wrong stack pointer.
            ResumeRecord &record = g_resumeRing[g_resumeRingNext++ % g_resumeRing.size()];
            record = ResumeRecord{running->id, static_cast<uint32_t>(running->invocations.size()), context.pc,
                                  static_cast<uint32_t>(_mm_cvtsi128_si32(context.r[29])),
                                  static_cast<uint32_t>(_mm_cvtsi128_si32(context.r[31]))};
        }
        try
        {
            m_insideInterrupt = !running->invocations.empty() && running->invocations.back().kind == GuestInvocationKind::Interrupt;
            m_guestExecuting.store(true, std::memory_order_release);
            function(m_rdram, &context, &m_runtime);
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
            // A recompiled function also returns here when it branches out of its own range (the
            // recompiler splits code into chunks; ~1.6 M times/s in an NBA match). When nothing is
            // pending, the rest of this loop would only look the next chunk up and call it: do
            // just that, with the same checks, instead of the whole round trip.
            // (PS2X_FAST_CHAIN=0 turns this off.)
            static const bool s_fastChain = [] { const char *e = std::getenv("PS2X_FAST_CHAIN"); return !(e && *e == '0'); }();
            if (s_fastChain)
            {
                const int runningId = running->id;
                for (;;)
                {
                    const uint32_t pc = context.pc;
                    if (pc == 0u || m_currentThreadId != runningId || &running->activeContext() != &context ||
                        m_rescheduleRequested || m_pendingEeTimerInterrupts != 0u || m_debugPublishCountdown == 0u ||
                        m_checkpointPending.load(std::memory_order_acquire) || running->resumeCompletion ||
                        (!m_pendingInvocations.empty() && running->invocations.empty()) || !m_runtime.hasFunction(pc))
                        break;
                    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
                    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
                        break;
                    --m_debugPublishCountdown;
                    publishDebugContext(context);
                    const PS2Runtime::RecompiledFunction next = m_runtime.lookupFunction(pc);
                    if (checkpointDue(kGuestDispatchCycles))
                        break; // as "continue" above: the code below handles what is due
                    context.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
                    {
                        ResumeRecord &record = g_resumeRing[g_resumeRingNext++ % g_resumeRing.size()];
                        record = ResumeRecord{runningId, static_cast<uint32_t>(running->invocations.size()), pc,
                                              static_cast<uint32_t>(_mm_cvtsi128_si32(context.r[29])),
                                              static_cast<uint32_t>(_mm_cvtsi128_si32(context.r[31]))};
                    }
                    m_insideInterrupt = !running->invocations.empty() && running->invocations.back().kind == GuestInvocationKind::Interrupt;
                    next(m_rdram, &context, &m_runtime);
                }
            }
#endif
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (const EeDispatcherTransfer &)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
            assert(preempted != nullptr);
            enqueueReady(*preempted, !m_timeSliceExpired);
            m_currentThreadId = 0;
            m_rescheduleRequested = false;
            m_timeSliceExpired = false;
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    markCheckpointPending();
    m_eventCv.notify_all();
}

void EeScheduler::postHostTask(std::function<void()> task)
{
    {
        std::lock_guard lock(m_eventMutex);
        const uint32_t id = ++m_nextHostTaskId;
        m_hostTasks.emplace(id, std::move(task));
        m_events.push_back(EeEvent{EeEventType::HostTask, id, 0});
        markCheckpointPending();
    }
    m_eventCv.notify_one();
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        markCheckpointPending();
    }
    m_eventCv.notify_one();
}

namespace
{
    // EE cycles not yet handed to the IOP (see accountCycles)
    uint64_t g_iopCyclesPending = 0u;
    constexpr uint64_t kIopBatchCycles = 8192u;

    // Guest PC ranges where a game only spins waiting for an event (see ps2xAddEeIdleLoop).
    struct EeIdleLoop
    {
        uint32_t begin;
        uint32_t end;
    };
    std::vector<EeIdleLoop> g_eeIdleLoops;

    bool eeIdleLoopAt(uint32_t pc) noexcept
    {
        static const bool s_disabled = std::getenv("PS2X_NO_IDLE_SLEEP") != nullptr;
        if (s_disabled)
            return false;
        for (const EeIdleLoop &loop : g_eeIdleLoops)
        {
            if (pc >= loop.begin && pc < loop.end)
                return true;
        }
        return false;
    }
}

// Called by game overrides at startup: [begin, end) is a loop that only polls memory written by
// interrupt handlers or other threads.
void ps2xAddEeIdleLoop(uint32_t begin, uint32_t end)
{
    g_eeIdleLoops.push_back({begin, end});
}

#if defined(__EMSCRIPTEN__)
static double g_eeSlowLast = 0.0; // PS2X_EE_SLOW: end of the last measured stretch (sleeps don't count)
#endif

#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
namespace
{
    // Mirror of PS2Memory::advanceEeTimers' batch on the web (it updates the timers once 2048 EE
    // cycles have accumulated; keep both numbers equal): lets fast checkpoints stop right at the
    // cycle where the timers would be updated, as they were before fast checkpoints.
    constexpr uint64_t kEeTimerBatchCycles = 2048u;
    uint64_t g_eeTimerBatchPending = 0u;
}
#endif

#if defined(__EMSCRIPTEN__)
void EeScheduler::armFastCheckpoints() noexcept
{
    static const bool s_enabled = [] { const char *e = std::getenv("PS2X_FAST_CHECKPOINTS"); return !(e && *e == '0'); }();
    if (!s_enabled)
        return;
    const uint64_t nextEventCycle = m_nextDeadlineCycle.load();
    uint64_t limit = m_sliceEndCycle;
    if (nextEventCycle != 0u && nextEventCycle < limit)
        limit = nextEventCycle;
    limit = std::min(limit, m_eeCycle + (kEeTimerBatchCycles - g_eeTimerBatchPending));
    limit = std::min(limit, m_eeCycle + (kIopBatchCycles - g_iopCyclesPending));
    m_fastCheckpointUntil.store(limit);
    // Posted from another thread meanwhile (posters set the flag or the deadline, then disarm):
    if (m_checkpointPending.load() || m_stopRequested.load() || m_pendingEeTimerInterrupts != 0u ||
        m_nextDeadlineCycle.load() != nextEventCycle)
        m_fastCheckpointUntil.store(0u);
}

bool EeScheduler::checkpointDueFull(uint32_t cycles) noexcept
{
    // Whatever this returns, the next fast window starts from the state it leaves
    struct Rearm
    {
        EeScheduler &scheduler;
        ~Rearm() { scheduler.armFastCheckpoints(); }
    } rearm{*this};
#else
bool EeScheduler::checkpointDue(uint32_t cycles) noexcept
{
#if defined(__ANDROID__)
    // The fast checkpoints of the web build (ee_scheduler.h), without its header changes: until the next cycle at which
    // anything can happen a checkpoint only adds its cycles.
    const uint64_t fastCycle = m_eeCycle + (cycles != 0u ? cycles : 1u);
    if (fastCycle < g_fastUntil.load(std::memory_order_relaxed) && !m_checkpointPending.load(std::memory_order_relaxed) &&
        !m_stopRequested.load(std::memory_order_relaxed))
    {
        m_eeCycle = fastCycle;
        return false;
    }
    struct Rearm
    {
        EeScheduler &s;
        ~Rearm()
        {
            static const bool s_enabled = [] { const char *e = std::getenv("PS2X_FAST_CHECKPOINTS"); return !(e && *e == '0'); }();
            if (!s_enabled)
                return;
            const uint64_t nextEventCycle = s.m_nextDeadlineCycle.load();
            uint64_t limit = s.m_sliceEndCycle;
            if (nextEventCycle != 0u && nextEventCycle < limit)
                limit = nextEventCycle;
            limit = std::min(limit, s.m_eeCycle + (kEeTimerBatchCycles - g_eeTimerBatchPending));
            limit = std::min(limit, s.m_eeCycle + (kIopBatchCycles - g_iopCyclesPending));
            g_fastUntil.store(limit);
            if (s.m_checkpointPending.load() || s.m_stopRequested.load() || s.m_pendingEeTimerInterrupts != 0u ||
                s.m_nextDeadlineCycle.load() != nextEventCycle)
                g_fastUntil.store(0u);
        }
    } rearm{*this};
#endif
#endif
    accountCycles(cycles);
#if defined(__EMSCRIPTEN__)
    {
        // PS2X_EE_SLOW=N (tests, e.g. ?env=PS2X_EE_SLOW=150): the game thread's work takes N% longer,
        // to reproduce a phone's slow EE on a desktop. Only at slice ends, so the check stays cheap.
        static const int s_eeSlowPercent = [] { const char *e = std::getenv("PS2X_EE_SLOW"); return e ? std::atoi(e) : 0; }();
        if (s_eeSlowPercent > 0 && m_eeCycle >= m_sliceEndCycle)
        {
            const double now = emscripten_get_now();
            const double busy = now - g_eeSlowLast;
            if (g_eeSlowLast != 0.0 && busy < 50.0)
            {
                const double until = now + busy * s_eeSlowPercent / 100.0;
                while (emscripten_get_now() < until)
                {
                }
            }
            g_eeSlowLast = emscripten_get_now();
        }
    }
#endif

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }

    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        markCheckpointPending();
        return true;
    }

    // [det] A registered wait loop goes on to the next timed event (in cycle order: only emulated state decides), at
    // most detIdleStep() at a time so interrupts and the threads they wake (the sound streamer) run between steps, and
    // whatever the host's clock says (the pacing in processDueDeadlines then waits for its wall-clock time). Checked at
    // every dispatch, not only at slice ends: Bloody Roar 4's loop at 0x29e6c0 spent 3/4 of the game thread spinning
    // through the dispatcher. Any other code just runs: no catch-up by the clock, no sleeping that turns host time into
    // cycles.
    if (eeDeterministic() && !g_eeIdleLoops.empty() && detIdleStep() != 0u)
    {
        const uint64_t nextEvent = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const GuestThread *running = currentThread();
        // (only with nothing else to run: what the loop waits for may be a thread of its own priority, which gets the
        // CPU at the slice end below)
        if (running != nullptr && nextEvent > m_eeCycle && eeIdleLoopAt(running->activeContext().pc) &&
            !hasReadyAtOrAbovePriority(running->currentPriority) && m_pendingInvocations.empty())
        {
            accountCycles(static_cast<uint32_t>(std::min<uint64_t>(nextEvent - m_eeCycle, detIdleStep())));
            if (m_eeCycle >= nextEvent)
                markCheckpointPending();
            // the loop's code runs again (it re-reads what it waits for) unless something is due now
            return m_checkpointPending.load(std::memory_order_acquire) || m_pendingEeTimerInterrupts != 0u;
        }
    }

    if (m_eeCycle < m_sliceEndCycle)
    {
        return false;
    }

    if (eeDeterministic())
    {
        const GuestThread *running = currentThread();
        if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
        {
            m_rescheduleRequested = true;
            m_timeSliceExpired = true;
            return true;
        }
        renewTimeSlice();
        return false;
    }

    // Wait-loop catch-up: generated code charges a flat 32 cycles per loop back-edge, far less
    // than the real cost of e.g. a 256-NOP spin, and IOP work done inside syscalls takes host
    // time without charging EE cycles. If an event is already overdue in wall-clock time, jump
    // emulated time forward to it instead of letting vblanks arrive at a fraction of 60 Hz.
    // Only warps; once the event is due in cycles the regular deadline logic above owns it
    // (it may be deferred, e.g. while an interrupt handler runs).
    const int64_t hostDeadline = m_nextHostDeadlineRep.load(std::memory_order_acquire);
    const uint64_t targetCycle = m_nextHostDeadlineCycle.load(std::memory_order_acquire);
#if defined(__EMSCRIPTEN__)
    const int64_t hostNow = std::chrono::steady_clock::now().time_since_epoch().count();
    // On a slow host (phones) the game's own work takes longer than on a PS2. Jumping time in
    // the middle of that work stretched it over most of the frame in emulated time, and the
    // game's sound streamer fed the SPU2 late (repeated blocks, crackling in the menus). Outside
    // the registered wait loops, time only jumps when it is far behind (20 ms): a short lag is
    // made up in the wait loops, where the game is only waiting anyway.
    // (PS2X_WARP_LAG_MS=N changes the margin, 0 jumps anywhere as before.)
    static const int64_t s_warpLag = [] { const char *e = std::getenv("PS2X_WARP_LAG_MS"); return (e ? std::atoll(e) : 20ll) * 1000000ll; }();
    auto warpLag = [this]() -> int64_t {
        const GuestThread *thread = currentThread();
        return thread != nullptr && eeIdleLoopAt(thread->activeContext().pc) ? 0 : s_warpLag;
    };
    if (hostDeadline != INT64_MAX && targetCycle > m_eeCycle && hostNow >= hostDeadline &&
        (s_warpLag == 0 || hostNow >= hostDeadline + warpLag()))
#else
    if (hostDeadline != INT64_MAX && targetCycle > m_eeCycle &&
        std::chrono::steady_clock::now().time_since_epoch().count() >= hostDeadline)
#endif
    {
#if defined(__EMSCRIPTEN__)
        // In a wait loop the lag piled up by the game's work (8 ms and more per frame on phones)
        // was made up in one jump: the IOP and the SPU2 ran through it with no EE code in between,
        // so the sound streamer missed the driver's half-buffer swaps (5 ms) and the SPU2 played
        // repeated blocks. Jump at most 1 ms at a time, so interrupts and the threads they wake
        // run between steps (in a wait loop the next step comes right away). Outside wait loops time
        // only jumps when far behind (above) and still does it at once.
        // (PS2X_WARP_STEP_US=N changes the step, 0 jumps all at once.)
        static const uint64_t s_warpStep = [] { const char *e = std::getenv("PS2X_WARP_STEP_US"); return (e ? std::strtoull(e, nullptr, 10) : 1000ull) * 294912ull / 1000ull; }();
        uint64_t warp = std::min<uint64_t>(targetCycle - m_eeCycle, 0xFFFFFFFFull);
        if (s_warpStep != 0u && currentThread() != nullptr && eeIdleLoopAt(currentThread()->activeContext().pc))
            warp = std::min(warp, s_warpStep);
#else
        const uint64_t warp = std::min<uint64_t>(targetCycle - m_eeCycle, 0xFFFFFFFFull);
#endif
        {
            static uint64_t s_warps = 0u, s_warpedCycles = 0u;
            static auto s_lastReport = std::chrono::steady_clock::now();
            ++s_warps;
            s_warpedCycles += warp;
            // Where the game was when time had to jump: loops spinning for an event (candidates for
            // ps2xAddEeIdleLoop, which sleeps instead of burning a core)
            static std::unordered_map<uint32_t, uint32_t> s_warpPcs;
            if (const GuestThread *spinning = currentThread())
                s_warpPcs[spinning->activeContext().pc]++;
            const auto now = std::chrono::steady_clock::now();
            if (now - s_lastReport >= std::chrono::seconds(5))
            {
                std::cerr << "[sched:warp] warps=" << s_warps << " cycles=" << s_warpedCycles
                          << " vsync=" << m_vsyncTick << " pendingInvocations=" << m_pendingInvocations.size()
                          << " eeCycle=" << m_eeCycle << std::endl;
                {
                    std::vector<std::pair<uint32_t, uint32_t>> top(s_warpPcs.begin(), s_warpPcs.end());
                    std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                    std::cerr << "[sched:warp] at pc";
                    for (size_t i = 0; i < top.size() && i < 8u; ++i)
                        std::cerr << " " << std::hex << top[i].first << std::dec << "=" << top[i].second;
                    std::cerr << std::endl;
                    // Bloody Roar 4 waiting for its draw queue to drain (0x29daf8): what the queue and the channels hold
                    uint32_t queueWaits = 0u;
                    for (const auto &entry : s_warpPcs)
                        if (entry.first >= 0x29DAF8u && entry.first <= 0x29DB30u)
                            queueWaits += entry.second;
                    if (queueWaits > 290u && currentThread())
                    {
                        const uint32_t gp = getRegU32(&currentThread()->context, 28);
                        const auto word = [&](uint32_t address) -> uint32_t {
                            uint32_t value = 0u;
                            address &= 0x1FFFFFFCu;
                            if (m_rdram && address <= PS2_RAM_SIZE - 4u)
                                std::memcpy(&value, m_rdram + address, 4);
                            return value;
                        };
                        std::cerr << "[queue] gp=" << std::hex << gp << " vars(-7070)";
                        for (uint32_t address = gp - 0x7070u; address < gp - 0x6fe0u; address += 4u)
                            std::cerr << " " << word(address);
                        const uint32_t head = word(gp - 0x6ff8u);
                        std::cerr << " | entries";
                        for (uint32_t i = 0; i < 12u; ++i)
                            std::cerr << " " << word(head - 24u + i * 4u);
                        std::cerr << " | sr=" << currentThread()->context.cop0_status << " vif1=" << m_runtime.memory().readIORegister(0x10009000u)
                                  << " gif=" << m_runtime.memory().readIORegister(0x1000A000u) << " dstat=" << m_runtime.memory().readIORegister(0x1000E010u)
                                  << " vif1stat=" << m_runtime.memory().readIORegister(0x10003C00u) << " gifstat=" << m_runtime.memory().readIORegister(0x10003020u)
                                  << std::dec << std::endl;
                    }
                    s_warpPcs.clear();
                }
                s_lastReport = now;
                s_warps = 0u;
                s_warpedCycles = 0u;
            }
        }
        accountCycles(static_cast<uint32_t>(warp));
        markCheckpointPending();
        return true;
    }

    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    // A game wait loop (registered by its override, e.g. "spin until the vsync counter moves"):
    // nothing can change until the next timed event or a posted one, so sleep until then
    // instead of spinning through the loop on a whole host core.
    // Emulated time keeps flowing with the clock while it sleeps (1 ms steps): advancing it in one
    // jump at the deadline ran the IOP and the SPU2 through a whole frame at once, with no EE
    // code in between, and the game's sound streamer (fed from the EE) fell behind the SPU2,
    // which then played repeated blocks (crackling).
    // Some systems (phones) wake a sleeping thread far later than asked: then time arrives in
    // bursts (choppy sound, uneven frames). Sleeping is dropped for good if wake-ups are late.
    static bool s_sleepUnreliable = false;
    static uint32_t s_sleeps = 0u, s_lateSleeps = 0u;
    static double s_maxLateMs = 0.0, s_sleptMs = 0.0;
    static auto s_sleepReport = std::chrono::steady_clock::now();
    if (running != nullptr && eeIdleLoopAt(running->activeContext().pc))
        g_frameDone = true;
    if (running != nullptr && hostDeadline != INT64_MAX && !s_sleepUnreliable && eeIdleLoopAt(running->activeContext().pc))
    {
        constexpr uint64_t kEeClockHz = 294912000ull;
        const auto until = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(hostDeadline));
        auto last = std::chrono::steady_clock::now();
        for (;;)
        {
            const auto stepEnd = std::min(until, last + std::chrono::milliseconds(1));
            {
                std::unique_lock lock(m_eventMutex);
                if (m_eventCv.wait_until(lock, stepEnd, [this]()
                                         { return !m_events.empty() || m_checkpointPending.load(std::memory_order_acquire) ||
                                                  m_stopRequested.load(std::memory_order_acquire); }))
                    break;
            }
            const auto now = std::chrono::steady_clock::now();
            const double lateMs = std::chrono::duration<double, std::milli>(now - stepEnd).count();
            ++s_sleeps;
            if (lateMs > 4.0)
                ++s_lateSleeps;
            s_maxLateMs = std::max(s_maxLateMs, lateMs);
            if (now - s_sleepReport >= std::chrono::seconds(5))
            {
                // Time asleep in the game's frame waits: the rest is the game thread's load (game
                // code, IOP, sound); near 100% it can't keep up with the frame rate
                const double windowMs = std::chrono::duration<double, std::milli>(now - s_sleepReport).count();
#if defined(__EMSCRIPTEN__)
                // Of the busy time: waiting for room in the GS ring (the VU1 worker behind)
                extern double g_ps2RingWaitMs;
                std::printf("[sched] idle sleeps %u, %u woke >4 ms late (max %.0f ms); game thread %.0f%% busy (%.0f%% waiting for the GS ring)\n",
                            s_sleeps, s_lateSleeps, s_maxLateMs, windowMs > 0.0 ? 100.0 * (1.0 - s_sleptMs / windowMs) : 0.0,
                            windowMs > 0.0 ? 100.0 * g_ps2RingWaitMs / windowMs : 0.0);
                g_ps2RingWaitMs = 0.0;
#else
                std::printf("[sched] idle sleeps %u, %u woke >4 ms late (max %.0f ms); game thread %.0f%% busy\n", s_sleeps, s_lateSleeps,
                            s_maxLateMs, windowMs > 0.0 ? 100.0 * (1.0 - s_sleptMs / windowMs) : 0.0);
#endif
                s_sleptMs = 0.0;
                if (s_sleeps >= 200u && s_lateSleeps * 20u > s_sleeps)
                {
                    s_sleepUnreliable = true;
                    std::printf("[sched] this system wakes threads late: the game spins in its wait loops instead of sleeping\n");
                }
                s_sleeps = s_lateSleeps = 0u;
                s_maxLateMs = 0.0;
                s_sleepReport = now;
            }
            const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
            s_sleptMs += static_cast<double>(ns) / 1e6;
            last = now;
            // Up to (not past) the deadline's cycle: reaching it stays with the logic above
            const uint64_t limit = m_nextHostDeadlineCycle.load(std::memory_order_acquire);
            uint64_t advance = ns * (kEeClockHz / 1000000ull) / 1000ull;
            if (limit <= m_eeCycle + 1u)
                advance = 0u;
            else
                advance = std::min<uint64_t>(advance, limit - m_eeCycle - 1u);
            if (advance != 0u)
                accountCycles(static_cast<uint32_t>(std::min<uint64_t>(advance, 0xFFFFFFFFull)));
            if (now >= until || m_checkpointPending.load(std::memory_order_acquire))
                break;
            const uint64_t nextEvent = m_nextDeadlineCycle.load(std::memory_order_acquire);
            if (nextEvent != 0u && m_eeCycle >= nextEvent)
                break;
        }
#if defined(__EMSCRIPTEN__)
        g_eeSlowLast = 0.0;
#endif
    }

    renewTimeSlice();
    return false;
}

// [det] The EE cycle as of the last accounting, for COP0 Count in deterministic mode (ps2UpdateCop0Count): the
// host's TSC there made every read of Count depend on the host's speed.
std::atomic<uint64_t> g_ps2EeCycleNow{0};

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
#if defined(__ANDROID__)
    uint64_t &m_accountedCycle = g_accountedCycle;
#endif
    // Also the cycles fast checkpoints added since the last accounting (see checkpointDue)
    m_eeCycle += std::max<uint64_t>(1u, cycles);
    const uint64_t elapsed = m_eeCycle - m_accountedCycle;
    m_accountedCycle = m_eeCycle;
    g_eeTimerBatchPending += elapsed;
    if (g_eeTimerBatchPending >= kEeTimerBatchCycles)
        g_eeTimerBatchPending = 0u;
#else
    const uint64_t elapsed = std::max<uint64_t>(1u, cycles);
    m_eeCycle += elapsed;
#endif
    g_ps2EeCycleNow.store(m_eeCycle, std::memory_order_relaxed);
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    // The IOP only runs once 8192 EE cycles have accumulated (IopEmulator::runEeCycles keeps a
    // carry), and this is called at every generated checkpoint (~7.6 M times/s in a match):
    // accumulate here and hand the IOP whole slices, instead of a call chain per checkpoint.
    // (File-scope rather than a member so ee_scheduler.h, included by all generated code, stays put.)
    g_iopCyclesPending += elapsed;
    if (g_iopCyclesPending >= kIopBatchCycles)
    {
        m_runtime.advanceIopEeCycles(g_iopCyclesPending);
        g_iopCyclesPending = 0u;
    }
    if (m_pendingEeTimerInterrupts != 0u)
    {
        markCheckpointPending();
    }
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    publishSnapshot();
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    if (params.priority < 1 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    invalidateThreadCache();
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        invalidateThreadCache();
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        target->status = EeThreadStatus::Suspended;
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 1 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    // [det] an idle yield: the caller would run again at once (nothing else ready at its priority or above)
    const bool idleYield = self && self->currentPriority == priority && !hasReadyAtOrAbovePriority(priority) &&
                           m_pendingInvocations.empty() && m_pendingEeTimerInterrupts == 0u &&
                           !m_checkpointPending.load(std::memory_order_acquire);
    if (self && self->currentPriority == priority)
    {
        enqueueReady(*self);
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        m_yieldServesInvocation = !m_pendingInvocations.empty();
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;

    // Threads that only yield to each other (Bloody Roar 4's movie loop and its idle thread, both
    // spinning on RotateThreadReadyQueue) renew their time slice at every switch, so checkpointDue()
    // never reaches the slice end where emulated time catches up with an overdue host deadline, and
    // the vsyncs came at ~3 Hz. Catch up here too (PS2X_YIELD_CATCHUP=0 turns it off).
    static const bool s_catchUp = []
    {
        const char *env = std::getenv("PS2X_YIELD_CATCHUP");
        return !(env && env[0] == '0');
    }();
    const int64_t hostDeadline = m_nextHostDeadlineRep.load(std::memory_order_acquire);
    const uint64_t targetCycle = m_nextHostDeadlineCycle.load(std::memory_order_acquire);
    if (eeDeterministic())
    {
        // [det] a fixed price per yield instead of "however late the clock says we are". An idle yield (Bloody Roar 4's
        // idle thread, between the end of a frame's work and the vblank) goes on to the next timed event, at most
        // detIdleStep() at a time, so interrupts and the threads they wake (the sound streamer) still run between steps,
        // instead of thousands of trips through the scheduler a frame. Only emulated state decides the step: the same on
        // both machines.
        uint64_t charge = kDetYieldCycles;
        const uint64_t nextEvent = m_nextDeadlineCycle.load(std::memory_order_acquire);
        if (idleYield && detIdleStep() != 0u && nextEvent > m_eeCycle + kDetYieldCycles)
            charge = std::min<uint64_t>(nextEvent - m_eeCycle, detIdleStep());
        accountCycles(static_cast<uint32_t>(charge));
        if (m_nextDeadlineCycle.load(std::memory_order_acquire) != 0u && m_eeCycle >= m_nextDeadlineCycle.load(std::memory_order_acquire))
            markCheckpointPending();
    }
    else if (s_catchUp && hostDeadline != INT64_MAX && targetCycle > m_eeCycle &&
        std::chrono::steady_clock::now().time_since_epoch().count() >= hostDeadline)
    {
        accountCycles(static_cast<uint32_t>(std::min<uint64_t>(targetCycle - m_eeCycle, 0xFFFFFFFFull)));
        markCheckpointPending();
    }

    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

namespace
{
    // PS2X_SEMA_TRACE=id[,id...]: log signals and waits on those semaphores (thread, pc, ra).
    bool semaTraced(int id)
    {
        static std::vector<int> s_ids = []
        {
            std::vector<int> ids;
            if (const char *env = std::getenv("PS2X_SEMA_TRACE"))
            {
                const char *cursor = env;
                while (*cursor)
                {
                    char *end = nullptr;
                    const long value = std::strtol(cursor, &end, 0);
                    if (end == cursor)
                        break;
                    ids.push_back(static_cast<int>(value));
                    cursor = (*end == ',') ? end + 1 : end;
                }
            }
            return ids;
        }();
        return std::find(s_ids.begin(), s_ids.end(), id) != s_ids.end();
    }
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    if (semaTraced(id))
    {
        const GuestThread *self = currentThread();
        std::cerr << "[sema] signal id=" << id << " isr=" << (interruptSafe ? 1 : 0) << " thread=" << m_currentThreadId
                  << " ra=0x" << std::hex << (self ? getRegU32(&self->activeContext(), 31) : 0u) << std::dec
                  << " vsync=" << m_vsyncTick << std::endl;
    }
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    if (semaTraced(id))
    {
        const GuestThread *self = currentThread();
        std::cerr << "[sema] wait id=" << id << " thread=" << m_currentThreadId
                  << " ra=0x" << std::hex << (self ? getRegU32(&self->activeContext(), 31) : 0u) << std::dec
                  << " vsync=" << m_vsyncTick << std::endl;
    }
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        static uint32_t s_unknownSemaLogs = 0;
        if (s_unknownSemaLogs < 32u)
        {
            ++s_unknownSemaLogs;
            const R5900Context &c = self->activeContext();
            RUNTIME_LOG("[WaitSema] unknown sema id=" << id << " thread=" << self->id << std::hex
                        << " ra=0x" << static_cast<uint32_t>(_mm_extract_epi32(c.r[31], 0))
                        << " s0=0x" << static_cast<uint32_t>(_mm_extract_epi32(c.r[16], 0))
                        << std::dec << std::endl);
        }
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        static uint32_t s_fastSemaLogs = 0;
        if (s_fastSemaLogs < 32u)
        {
            ++s_fastSemaLogs;
            const R5900Context &c = self->activeContext();
            RUNTIME_LOG("[WaitSema] immediate id=" << id << " countLeft=" << object->count
                        << " thread=" << self->id << std::hex
                        << " ra=0x" << static_cast<uint32_t>(_mm_extract_epi32(c.r[31], 0))
                        << std::dec << std::endl);
        }
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    markCheckpointPending();
}

void EeScheduler::queueInvocationDelayed(GuestInvocation invocation, uint64_t delayCycles, std::chrono::microseconds delayHost)
{
    assertExecutor();
    uint32_t id = m_nextDelayedInvocationId++;
    if (id == 0u)
        id = m_nextDelayedInvocationId++;
    m_delayedInvocations.emplace(id, std::move(invocation));
    scheduleEvent(m_eeCycle + std::max<uint64_t>(delayCycles, 1u),
                  std::chrono::steady_clock::now() + delayHost,
                  EeEvent{EeEventType::DelayedInvocation, id, 0});
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    const uint32_t top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    if (top == 0u)
    {
        throw std::runtime_error("EE invocation stack space exhausted");
    }
    m_invocationStackTops.emplace(key, top);
    return top;
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    if (dmac)
    {
        static uint32_t s_dmacIrqLogs = 0;
        if (s_dmacIrqLogs < 24u)
        {
            ++s_dmacIrqLogs;
            uint32_t registered = 0;
            for (const auto &[id, handler] : handlers)
            {
                (void)id;
                if (handler.cause == cause)
                {
                    ++registered;
                }
            }
            std::ostringstream addrs;
            for (const auto &[id, handler] : handlers)
            {
                addrs << " {cause=" << handler.cause << std::hex << " fn=0x" << handler.handler
                      << " arg=0x" << handler.argument << std::dec << " en=" << handler.enabled << "}";
            }
            RUNTIME_LOG("[dmac-irq] cause=" << cause << " enabledMask=0x" << std::hex << mask << std::dec
                        << " handlersForCause=" << registered << " totalHandlers=" << handlers.size()
                        << addrs.str() << std::endl);
        }
    }
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        return;
    }
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick;
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

// One-entry cache for thread(): the run loop looks up the current thread after every dispatched
// guest function. unordered_map elements never move, so the pointer stays valid until the thread
// record is erased (invalidateThreadCache() at every erase/clear).
namespace
{
    const EeScheduler *s_threadCacheOwner = nullptr;
    int s_threadCacheId = 0;
    GuestThread *s_threadCachePtr = nullptr;

    void invalidateThreadCache()
    {
        s_threadCacheOwner = nullptr;
        s_threadCachePtr = nullptr;
    }
}

GuestThread *EeScheduler::thread(int id)
{
    if (s_threadCacheOwner == this && s_threadCacheId == id)
    {
        return s_threadCachePtr;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return nullptr;
    }
    s_threadCacheOwner = this;
    s_threadCacheId = id;
    s_threadCachePtr = &it->second;
    return &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    // A callback the kernel would run synchronously inside a syscall (libmpeg NODATA) is
    // queued as an invocation tagged with its caller; it sees the caller's thread id.
    const auto it = m_threads.find(m_currentThreadId);
    if (it != m_threads.end() && !it->second.invocations.empty())
    {
        const GuestInvocation &top = it->second.invocations.back();
        if (top.kind == GuestInvocationKind::RpcCallback && (top.tag >> 32) == kInvocationCallerTag)
            return static_cast<int>(static_cast<uint32_t>(top.tag));
    }
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot()
{
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        const R5900Context &context = item.activeContext();
        snapshot.pc = context.pc;
        snapshot.ra = getRegU32(&context, 31);
        snapshot.sp = getRegU32(&context, 29);
        snapshot.contextGp = getRegU32(&context, 28);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        snapshot.invocationDepth = static_cast<uint32_t>(item.invocations.size());
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    // PS2X_THREAD_STATS=1: host time per guest thread (time between switches goes to the thread
    // that was switched in), printed every 5 s with priority and entry point.
    static const bool s_threadStats = [] { const char *e = std::getenv("PS2X_THREAD_STATS"); return e && *e == '1'; }();
    if (s_threadStats)
    {
        struct Slot { uint64_t ticks = 0; uint32_t entry = 0; int priority = 0; uint32_t switches = 0; };
        static Slot s_slots[256];
        static int s_lastId = -1;
        static uint64_t s_lastTsc = ps2xStatTicks(), s_windowTsc = s_lastTsc;
        static auto s_windowStart = std::chrono::steady_clock::now();
        const uint64_t tsc = ps2xStatTicks();
        if (s_lastId >= 0)
            s_slots[s_lastId & 255].ticks += tsc - s_lastTsc;
        s_lastTsc = tsc;
        s_lastId = item.id;
        Slot &slot = s_slots[item.id & 255];
        slot.entry = item.entry;
        slot.priority = item.currentPriority;
        ++slot.switches;
        if (std::chrono::steady_clock::now() - s_windowStart >= std::chrono::seconds(5))
        {
            const double span = static_cast<double>(tsc - s_windowTsc) / 100.0;
            std::fprintf(stderr, "[threads]");
            for (int i = 0; i < 256; ++i)
                if (s_slots[i].ticks > (tsc - s_windowTsc) / 200u) // >0.5%
                    std::fprintf(stderr, " id%d(prio %d, entry 0x%X): %.1f%% %u sw;", i, s_slots[i].priority,
                                 s_slots[i].entry, static_cast<double>(s_slots[i].ticks) / span, s_slots[i].switches);
            std::fprintf(stderr, "\n");
            for (Slot &s : s_slots)
                s.ticks = 0, s.switches = 0;
            s_windowTsc = tsc;
            s_windowStart = std::chrono::steady_clock::now();
        }
    }
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        markCheckpointPending();
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    // Called after every dispatched guest function: when nothing was posted, no timer fired and
    // no deadline is due, skip the mutexes, the clock read and the event queue (the deque
    // alone allocates). Posting sets m_checkpointPending under the mutex.
    if (!m_checkpointPending.load(std::memory_order_acquire) && m_pendingEeTimerInterrupts == 0u &&
        !m_stopRequested.load(std::memory_order_acquire))
    {
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        if (nextEventCycle == 0u || m_eeCycle < nextEventCycle)
        {
            applyPendingPreemption();
            return;
        }
    }
    reportSchedStats();
    processDueDeadlines();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            dispatchIrq(false, 9u + timer);
        }
    }
    std::deque<EeEvent> pending;
    {
        std::lock_guard lock(m_eventMutex);
        pending.swap(m_events);
    }
    for (const EeEvent &event : pending)
    {
        processEvent(event);
    }

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue || m_stopRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = std::chrono::steady_clock::now();
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (now < pacingDeadline)
            {
                const auto pacingStart = std::chrono::steady_clock::now();
                g_schedStats.pacingWaits++;
                for (const ScheduledEvent &item : m_deadlines)
                    if (item.deadlineCycle <= m_eeCycle && item.hostDeadline == pacingDeadline)
                        g_schedStats.pacingByType[static_cast<int>(item.event.type) & 15]++;
                struct PacingTimer { std::chrono::steady_clock::time_point start; ~PacingTimer() { g_schedStats.pacingNs += (std::chrono::steady_clock::now() - start).count(); } } pacingTimer{pacingStart};
                m_eventCv.wait_until(lock, pacingDeadline, [this]()
                                     { return !m_events.empty() ||
                                              m_stopRequested.load(std::memory_order_acquire); });
                if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
                {
                    updateNextDeadline();
                    return;
                }
            }

            // [det] due by cycle alone: the wait above already held the game back to the clock, and which events run
            // now (rather than at some later check) must not depend on how far each host deadline happens to be.
            const auto pacedNow = std::chrono::steady_clock::now();
            const bool det = eeDeterministic();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow, det](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       (det || item.hostDeadline <= pacedNow); });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                if (const GuestThread *running = currentThread(); running != nullptr && eeIdleLoopAt(running->activeContext().pc))
                    g_frameDone = true;
                if (holdVBlank(scheduled.hostDeadline))
                {
                    scheduleEvent(scheduled.deadlineCycle + microsecondsToEeCycles(kVBlankHoldStepUs),
                                  scheduled.hostDeadline + std::chrono::microseconds(kVBlankHoldStepUs), scheduled.event);
                    continue;
                }
                // After a stall (the host was busy, data came late) carry on from now: catching
                // up the lost frames back to back made picture and sound run slow, then fast.
                auto base = scheduled.hostDeadline;
                const auto now = std::chrono::steady_clock::now();
                if (now - base > 2 * kVBlankPeriod)
                    base = now - kVBlankPeriod;
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              base + kVBlankDuration,
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                scheduleEvent(scheduled.deadlineCycle + kVBlankPeriodCycles,
                              base + kVBlankPeriod,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
            }
            processEvent(scheduled.event);
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        ++m_vsyncTick;
        detHashVsync(m_runtime.memory().getRDRAM(), m_vsyncTick, m_eeCycle);
        // [netplay] online: this frame's pads (sends ours, waits for the other player's). Before the vblank interrupt,
        // so the game's vblank handlers already read the frame's inputs.
        ps2_net::onVsync(m_vsyncTick, m_runtime.memory().getRDRAM(), &m_runtime);
        ps2_gsdump::vsync(m_runtime.memory().gs(), static_cast<int>(m_vsyncTick & 1u));
        ps2xvu::displayRegisters();
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        // GS CSR.VSINT latches at every vblank start until the CPU writes 1 to clear it.
        m_runtime.memory().gs().csr.fetch_or(0x8ull, std::memory_order_acq_rel);
        if ((m_vsyncTick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        dispatchIrq(false, 2u);
        break;
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    case EeEventType::HostTask:
    {
        std::function<void()> task;
        {
            std::lock_guard lock(m_eventMutex);
            auto it = m_hostTasks.find(event.id);
            if (it != m_hostTasks.end())
            {
                task = std::move(it->second);
                m_hostTasks.erase(it);
            }
        }
        if (task)
            task();
        break;
    }
    case EeEventType::DelayedInvocation:
    {
        auto it = m_delayedInvocations.find(event.id);
        if (it == m_delayedInvocations.end())
        {
            break;
        }
        GuestInvocation invocation = std::move(it->second);
        m_delayedInvocations.erase(it);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
    {
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = std::chrono::steady_clock::now() + eeCyclesToHostDuration(timerCycles);
        // [det] which comes first is decided by cycles, not by wall-clock times that depend on how far behind the
        // host happens to be
        const bool timerFirst = eeDeterministic()
                                    ? (m_deadlines.empty() || m_eeCycle + timerCycles < deadlineCycle)
                                    : timerHostDeadline < hostDeadline;
        if (timerFirst)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }

    const auto idleStart = std::chrono::steady_clock::now();
    const bool signaled = m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() ||
                                                        m_stopRequested.load(std::memory_order_acquire); });
    g_schedStats.idleWaits++;
    g_schedStats.idleNs += (std::chrono::steady_clock::now() - idleStart).count();
    reportSchedStats();
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        markCheckpointPending();
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    m_eventCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
#if defined(__EMSCRIPTEN__)
    struct Disarm
    {
        EeScheduler &scheduler;
        ~Disarm() { scheduler.disarmFastCheckpoints(); } // after the new deadline is stored
    } disarm{*this};
#elif defined(__ANDROID__)
    struct Disarm
    {
        ~Disarm() { g_fastUntil.store(0u); } // after the new deadline is stored
    } disarm;
#endif
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        m_nextHostDeadlineRep.store(INT64_MAX, std::memory_order_release);
        return;
    }
    {
        const auto earliestHost = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                                   [](const ScheduledEvent &left, const ScheduledEvent &right)
                                                   { return left.hostDeadline < right.hostDeadline; });
        m_nextHostDeadlineCycle.store(earliestHost->deadlineCycle, std::memory_order_release);
        m_nextHostDeadlineRep.store(earliestHost->hostDeadline.time_since_epoch().count(), std::memory_order_release);
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
#if defined(__EMSCRIPTEN__)
    disarmFastCheckpoints();
#elif defined(__ANDROID__)
    g_fastUntil.store(0u);
#endif
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

void EeScheduler::publishDebugContext(const R5900Context &context)
{
    m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
    m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
    m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
    m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);
}

void EeScheduler::publishIdleDebugContext()
{
    // Temporary IRQ/RPC/alarm invocations deliberately return to PC=0. Once
    // the scheduler is idle, show a real EE thread context instead of leaving
    // the debugger pinned to that completed dispatcher frame.
    const GuestThread *selected = thread(kMainThreadId);
    if (!selected)
    {
        for (const auto &[id, candidate] : m_threads)
        {
            if (id > 0 && candidate.status != EeThreadStatus::Dormant)
            {
                selected = &candidate;
                break;
            }
        }
    }

    if (selected)
    {
        publishDebugContext(selected->activeContext());
    }
}
