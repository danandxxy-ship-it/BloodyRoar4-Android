// The IOP and the SPU2 (sound) on a thread of their own (Android; PS2X_IOP_THREAD=0 keeps them on the game's thread).
// Included by ps2_runtime.cpp.
//
// The game's thread hands over the time that passed in slices of about half a millisecond and goes on. Everything else
// it does with the IOP (RPC, SIF transfers, IOP memory) first waits for the slice under way (sync). What the IOP needs
// from the game's side in the middle of a slice (EE memory, interrupts, EE functions) is a request the game's thread
// serves at its next slice or wait, while the IOP's thread stands still: game state is only ever touched by the game's thread.
#include <condition_variable>
#include <thread>
#if defined(__ANDROID__) || defined(__linux__)
#include <pthread.h>
#include <sys/resource.h>
#endif

namespace ps2xiop
{
    enum State : int { kIdle, kRun, kRequest, kExit };
    constexpr uint64_t kSlice = 147456u;           // EE cycles: 0.5 ms
    constexpr uint64_t kMaxBehind = 4u * 147456u;  // more than this not handed over yet: wait
    static std::atomic<int> g_state{kIdle};
    static std::mutex g_mutex;
    static std::condition_variable g_toWorker, g_toGame;
    static std::function<void()> const *g_request = nullptr;
    static uint64_t g_cycles = 0u;  // the slice under way
    static uint64_t g_pending = 0u; // game's thread: not handed over yet
    static bool g_serving = false;  // game's thread
    static bool g_active = false;
    static std::thread g_thread;
    static std::thread::id g_game; // the game's thread: the one that hands over time
    static ps2x::iop::IopSubsystem *g_iop = nullptr;
    static thread_local bool t_worker = false;
    static uint64_t g_waitNs = 0u, g_waits = 0u, g_requests = 0u, g_slices = 0u;

    static void setState(int state, std::condition_variable &cv)
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_state.store(state, std::memory_order_release);
        }
        cv.notify_one();
    }

    // IOP's thread: run fn on the game's thread
    static void onGame(const std::function<void()> &fn)
    {
        if (!t_worker)
        {
            fn();
            return;
        }
        std::unique_lock<std::mutex> lock(g_mutex);
        g_request = &fn;
        g_state.store(kRequest, std::memory_order_release);
        g_toGame.notify_one();
        g_toWorker.wait(lock, [] { return g_state.load(std::memory_order_acquire) == kRun; });
    }

    static void serve()
    {
        g_serving = true;
        ++g_requests;
        (*g_request)();
        g_serving = false;
        setState(kRun, g_toWorker);
    }

    static void waitIdle()
    {
        if (g_state.load(std::memory_order_acquire) == kIdle)
            return;
        const auto start = std::chrono::steady_clock::now();
        for (;;)
        {
            const int state = g_state.load(std::memory_order_acquire);
            if (state == kIdle || state == kExit)
                break;
            if (state == kRequest)
            {
                serve();
                continue;
            }
            std::unique_lock<std::mutex> lock(g_mutex);
            g_toGame.wait(lock, [] { return g_state.load(std::memory_order_acquire) != kRun; });
        }
        ++g_waits;
        g_waitNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }

    // Before the game's side touches the IOP: the slice under way is over
    static void sync()
    {
        if (!g_active || g_serving || g_game != std::this_thread::get_id())
            return;
        waitIdle();
    }

    static void report()
    {
        static auto s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - s_last).count();
        if (secs < 5.0)
            return;
        std::fprintf(stderr, "[iopthread] slices/s=%.0f requests/s=%.0f waits/s=%.0f game waited %.1f ms/s\n", g_slices / secs,
                     g_requests / secs, g_waits / secs, static_cast<double>(g_waitNs) * 1e-6 / secs);
        g_slices = g_requests = g_waits = g_waitNs = 0u;
        s_last = now;
    }

    // False: not active, the caller runs the IOP itself
    static bool advance(uint64_t cycles)
    {
        if (!g_active)
            return false;
        if (g_game == std::thread::id{})
            g_game = std::this_thread::get_id();
        g_pending += cycles;
        if (g_serving || t_worker)
            return true;
        if (g_state.load(std::memory_order_acquire) == kRequest)
            serve();
        if (g_pending < kSlice)
            return true;
        if (g_state.load(std::memory_order_acquire) != kIdle)
        {
            if (g_pending < kMaxBehind)
                return true;
            waitIdle();
        }
        g_cycles = g_pending;
        g_pending = 0u;
        ++g_slices;
        setState(kRun, g_toWorker);
        report();
        return true;
    }

    static void run()
    {
        t_worker = true;
#if defined(__ANDROID__) || defined(__linux__)
        pthread_setname_np(pthread_self(), "IOP");
        setpriority(PRIO_PROCESS, 0, -10);
#endif
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(g_mutex);
                g_toWorker.wait(lock, [] { const int s = g_state.load(std::memory_order_acquire); return s == kRun || s == kExit; });
            }
            if (g_state.load(std::memory_order_acquire) == kExit)
                return;
            g_iop->runEeCycles(g_cycles);
            setState(kIdle, g_toGame);
        }
    }

    // What the IOP calls: files stay on the calling thread (they have their own lock), the rest goes to the game's
    class Host final : public ps2x::iop::IopHost
    {
    public:
        ps2x::iop::IopHost *to = nullptr;

        bool readGuest(uint32_t a, void *d, size_t n) const override { bool r = false; onGame([&] { r = to->readGuest(a, d, n); }); return r; }
        bool writeGuest(uint32_t a, const void *s, size_t n) override { bool r = false; onGame([&] { r = to->writeGuest(a, s, n); }); return r; }
        bool zeroGuest(uint32_t a, size_t n) override { bool r = false; onGame([&] { r = to->zeroGuest(a, n); }); return r; }
        bool normalizeGuestAddress(uint32_t a, uint32_t &o) const override { bool r = false; onGame([&] { r = to->normalizeGuestAddress(a, o); }); return r; }
        bool readIopMemory(uint32_t a, void *d, size_t n) const override { bool r = false; onGame([&] { r = to->readIopMemory(a, d, n); }); return r; }
        bool writeIopMemory(uint32_t a, const void *s, size_t n) override { bool r = false; onGame([&] { r = to->writeIopMemory(a, s, n); }); return r; }
        bool zeroIopMemory(uint32_t a, size_t n) override { bool r = false; onGame([&] { r = to->zeroIopMemory(a, n); }); return r; }
        bool normalizeIopAddress(uint32_t a, uint32_t &o) const override { bool r = false; onGame([&] { r = to->normalizeIopAddress(a, o); }); return r; }
        uint32_t allocateIopHandle(ps2x::iop::IopHandleKind k) override { uint32_t r = 0; onGame([&] { r = to->allocateIopHandle(k); }); return r; }
        uint32_t allocateGuest(uint32_t n, uint32_t al) override { uint32_t r = 0; onGame([&] { r = to->allocateGuest(n, al); }); return r; }
        void freeGuest(uint32_t a) override { onGame([&] { to->freeGuest(a); }); }
        void audioCommand(uint32_t s, uint32_t f, ps2x::iop::GuestBuffer a, ps2x::iop::GuestBuffer b) override { onGame([&] { to->audioCommand(s, f, a, b); }); }
        std::string hostPath(ps2x::iop::HostPathKind k) const override { std::string r; onGame([&] { r = to->hostPath(k); }); return r; }
        std::string translateGuestPath(std::string_view p) const override { std::string r; onGame([&] { r = to->translateGuestPath(p); }); return r; }
        uint64_t openHostFile(std::string_view p) override { return to->openHostFile(p); }
        bool hostFileSize(uint64_t h, uint64_t &n) const override { return to->hostFileSize(h, n); }
        bool readHostFile(uint64_t h, uint64_t o, void *d, size_t n, size_t &g) override { return to->readHostFile(h, o, d, n, g); }
        void closeHostFile(uint64_t h) override { to->closeHostFile(h); }
        int32_t memoryCard(const ps2x::iop::MemoryCardRequest &q) override { int32_t r = 0; onGame([&] { r = to->memoryCard(q); }); return r; }
        bool readCdSectors(uint32_t l, uint32_t c, void *d, size_t n) override { bool r = false; onGame([&] { r = to->readCdSectors(l, c, d, n); }); return r; }
        bool hasGuestFunction(uint32_t a) const override { bool r = false; onGame([&] { r = to->hasGuestFunction(a); }); return r; }
        bool invokeGuestFunction(uint64_t t, uint32_t f, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t *o) override
        {
            bool r = false;
            onGame([&] { r = to->invokeGuestFunction(t, f, a, b, c, d, o); });
            return r;
        }
        bool sendSifCommand(uint32_t c, const void *p, size_t n) override { bool r = false; onGame([&] { r = to->sendSifCommand(c, p, n); }); return r; }
        bool findEeRpcServer(uint32_t s, ps2x::iop::EeRpcServerInfo &i) const override { bool r = false; onGame([&] { r = to->findEeRpcServer(s, i); }); return r; }
        bool callEeRpcServer(uint32_t s, uint32_t f, const void *d, size_t n, std::function<void(uint32_t)> done) override
        {
            bool r = false;
            // the answer comes on the game's thread, some time later
            onGame([&] { r = to->callEeRpcServer(s, f, d, n, [done = std::move(done)](uint32_t result) { sync(); done(result); }); });
            return r;
        }
        void log(ps2x::iop::LogLevel l, std::string_view m) override { to->log(l, m); }
    };
    static Host g_host;

    static void start(ps2x::iop::IopSubsystem &iop)
    {
#if defined(__ANDROID__)
        const char *e = std::getenv("PS2X_IOP_THREAD");
        if (g_active || (e && *e == '0'))
            return;
        g_iop = &iop;
        g_state.store(kIdle);
        g_thread = std::thread(run);
        g_active = true;
#else
        (void)iop;
#endif
    }

    static void stop()
    {
        if (!g_active)
            return;
        waitIdle();
        setState(kExit, g_toWorker);
        g_thread.join();
        g_active = false;
    }
}
