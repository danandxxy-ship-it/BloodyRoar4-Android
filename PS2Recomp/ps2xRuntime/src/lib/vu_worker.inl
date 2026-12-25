// Included by ps2_vif1_interpreter.cpp: see vu_worker.h

namespace ps2xvu
{
    enum class Kind : uint32_t { Skip, Vif1, Gif, Reset, Code, Display };
    struct alignas(16) Record
    {
        Kind kind;
        uint32_t size;  // of the data after this header
        uint32_t total; // header + data, rounded up to 16
        uint32_t info;  // Gif: path | directHl << 8; Display: 1 = a flip
    };
    struct Display
    {
        uint64_t pmode = 0, smode2 = 0, dispfb1 = 0, display1 = 0, dispfb2 = 0, display2 = 0, bgcolor = 0;
        bool operator==(const Display &o) const { return !std::memcmp(this, &o, sizeof(*this)); }
    };
    constexpr uint64_t kRing = 32u << 20;
    constexpr uint64_t kPiece = 8u << 20;

    struct Worker
    {
        uint8_t *ring = nullptr;
        alignas(64) std::atomic<uint64_t> written{0};
        alignas(64) std::atomic<uint64_t> done{0};
        alignas(64) std::atomic<uint32_t> workerSleeps{0}, waiters{0};
        std::mutex mutex;
        std::condition_variable wake, idle;

        PS2Memory *owner = nullptr; // the game's
        PS2Memory *memory = nullptr; // the worker's: VIF1 state only, VU1 memory shared with the game's
        GifArbiter *arbiter = nullptr;
        GS *gs = nullptr;

        Display sent, shown; // last queued; as reached by the worker (presentMutex)
        std::mutex present;
        uint64_t flipsQueued = 0;
        std::atomic<uint64_t> flipsDone{0};

        // 5 s report
        uint64_t busyNs = 0;
        std::atomic<uint64_t> waitNs{0}, bytes{0}, peak{0};
        std::atomic<uint32_t> syncs{0}, records{0};
    };
    static std::atomic<bool> g_active{false};
    static thread_local bool t_worker = false;
    static Worker &w()
    {
        static Worker *s = new Worker; // never destroyed: the thread runs until the process ends
        return *s;
    }
    static uint64_t nowNs()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    bool active() { return g_active.load(std::memory_order_relaxed); }
    bool onWorker() { return t_worker; }
    std::mutex &presentMutex() { return w().present; }

    template <typename Done>
    static void waitUntil(const Done &isDone)
    {
        if (isDone())
            return;
        Worker &q = w();
        const uint64_t start = nowNs();
        for (int i = 0; i < 2000 && !isDone(); ++i)
            std::this_thread::yield();
        if (!isDone())
        {
            q.waiters.fetch_add(1, std::memory_order_seq_cst);
            std::unique_lock<std::mutex> lock(q.mutex);
            while (!isDone())
                q.idle.wait_for(lock, std::chrono::milliseconds(1));
            q.waiters.fetch_sub(1, std::memory_order_seq_cst);
        }
        q.waitNs.fetch_add(nowNs() - start, std::memory_order_relaxed);
    }

    void sync()
    {
        if (!active() || t_worker)
            return;
        Worker &q = w();
        const uint64_t end = q.written.load(std::memory_order_acquire);
        if (q.done.load(std::memory_order_acquire) >= end)
            return;
        q.syncs.fetch_add(1, std::memory_order_relaxed);
        waitUntil([&] { return q.done.load(std::memory_order_acquire) >= end; });
    }

    // Room for one record (one producer: the game thread); publish() makes it visible
    static Record *reserve(Kind kind, uint32_t size, uint32_t info)
    {
        Worker &q = w();
        const uint32_t total = static_cast<uint32_t>((sizeof(Record) + size + 15u) & ~15u);
        uint64_t at = q.written.load(std::memory_order_relaxed);
        const uint64_t left = kRing - (at & (kRing - 1u));
        if (left < total)
        {
            waitUntil([&] { return at + left - q.done.load(std::memory_order_acquire) <= kRing; });
            *reinterpret_cast<Record *>(q.ring + (at & (kRing - 1u))) = Record{Kind::Skip, 0u, static_cast<uint32_t>(left), 0u};
            at += left;
            q.written.store(at, std::memory_order_release);
        }
        waitUntil([&] { return at + total - q.done.load(std::memory_order_acquire) <= kRing; });
        Record *r = reinterpret_cast<Record *>(q.ring + (at & (kRing - 1u)));
        *r = Record{kind, size, total, info};
        return r;
    }
    static void publish(const Record *r)
    {
        Worker &q = w();
        const uint64_t at = q.written.load(std::memory_order_relaxed) + r->total;
        q.written.store(at, std::memory_order_seq_cst);
        q.records.fetch_add(1, std::memory_order_relaxed);
        q.bytes.fetch_add(r->total, std::memory_order_relaxed);
        const uint64_t behind = at - q.done.load(std::memory_order_relaxed);
        if (behind > q.peak.load(std::memory_order_relaxed))
            q.peak.store(behind, std::memory_order_relaxed);
        if (q.workerSleeps.load(std::memory_order_seq_cst))
        {
            std::lock_guard<std::mutex> lock(q.mutex);
            q.wake.notify_one();
        }
    }

    void displayRegisters()
    {
        if (!queueing())
            return;
        Worker &q = w();
        const GSRegisters &g = q.owner->gs();
        const Display now{g.pmode, g.smode2, g.dispfb1, g.display1, g.dispfb2, g.display2, g.bgcolor};
        if (now == q.sent)
            return;
        const bool flip = now.dispfb1 != q.sent.dispfb1 || now.dispfb2 != q.sent.dispfb2;
        q.sent = now;
        Record *r = reserve(Kind::Display, sizeof(Display), flip ? 1u : 0u);
        std::memcpy(r + 1, &now, sizeof(now));
        publish(r);
        if (flip)
        {
            // The game stays at most one picture ahead
            ++q.flipsQueued;
            waitUntil([&] { return q.flipsQueued - q.flipsDone.load(std::memory_order_acquire) < 2u; });
        }
    }

    void vif1(const ps2_gsdump::Span *spans, size_t count)
    {
        uint64_t bytes = 0;
        for (size_t i = 0; i < count; ++i)
            bytes += spans[i].size;
        bytes &= ~3ull;
        if (bytes == 0u)
            return;
        displayRegisters();
        if (bytes > kPiece)
        {
            // Never seen: the worker's VIF1 can't take a command split between two records, so do it in one, here
            std::vector<uint8_t> all;
            all.reserve(bytes);
            for (size_t i = 0; i < count; ++i)
                all.insert(all.end(), spans[i].data, spans[i].data + spans[i].size);
            sync();
            t_worker = true;
            w().memory->processVIF1Data(all.data(), static_cast<uint32_t>(bytes));
            w().arbiter->drain();
            t_worker = false;
            return;
        }
        Record *r = reserve(Kind::Vif1, static_cast<uint32_t>(bytes), 0u);
        uint8_t *out = reinterpret_cast<uint8_t *>(r + 1);
        uint64_t left = bytes;
        for (size_t i = 0; i < count && left; ++i)
        {
            const uint64_t take = std::min<uint64_t>(left, spans[i].size);
            std::memcpy(out, spans[i].data, take);
            out += take;
            left -= take;
        }
        publish(r);
    }

    void gif(int path, const uint8_t *data, uint32_t sizeBytes, bool directHl)
    {
        displayRegisters();
        sizeBytes &= ~15u;
        while (sizeBytes)
        {
            const uint32_t take = std::min<uint32_t>(sizeBytes, kPiece); // (a GIF packet may continue in the next piece)
            Record *r = reserve(Kind::Gif, take, static_cast<uint32_t>(path) | (directHl ? 0x100u : 0u));
            std::memcpy(r + 1, data, take);
            publish(r);
            data += take;
            sizeBytes -= take;
        }
    }

    void direct(const uint8_t *data, uint32_t sizeBytes) { w().gs->processGIFPacket(data, sizeBytes); }
    void vif1Reset() { publish(reserve(Kind::Reset, 0u, 0u)); }
    void codeModified() { publish(reserve(Kind::Code, 0u, 0u)); }

    void displayRequest(GSPresentationRequest &request)
    {
        const Display &d = w().shown;
        request.pmode = d.pmode;
        request.smode2 = d.smode2;
        request.dispfb1 = d.dispfb1;
        request.display1 = d.display1;
        request.dispfb2 = d.dispfb2;
        request.display2 = d.display2;
        request.bgcolor = d.bgcolor;
    }

    static void report(uint64_t now)
    {
        static uint64_t s_last = now;
        if (now - s_last < 5000000000ull)
            return;
        Worker &q = w();
        const double secs = static_cast<double>(now - s_last) * 1e-9;
        std::fprintf(stderr, "[vuthread] busy=%.0f%% game waited %.1f ms/s, syncs/s=%.1f records/s=%.0f MB/s=%.1f peak=%.2f MB\n",
                     static_cast<double>(q.busyNs) * 1e-7 / secs, static_cast<double>(q.waitNs.exchange(0)) * 1e-6 / secs,
                     q.syncs.exchange(0) / secs, q.records.exchange(0) / secs, static_cast<double>(q.bytes.exchange(0)) / 1048576.0 / secs,
                     static_cast<double>(q.peak.exchange(0)) / 1048576.0);
        q.busyNs = 0;
        s_last = now;
    }

    static void resetVif(PS2Memory &memory);
    static void bumpCode(PS2Memory &memory);

    static void run()
    {
        t_worker = true;
#if defined(__ANDROID__) || defined(__linux__)
        pthread_setname_np(pthread_self(), "VU1");
        setpriority(PRIO_PROCESS, 0, -10);
#endif
        Worker &q = w();
        uint64_t at = 0;
        uint64_t busySince = nowNs();
        for (;;)
        {
            if (q.written.load(std::memory_order_acquire) == at)
            {
                const uint64_t idleFrom = nowNs();
                q.busyNs += idleFrom - busySince;
                report(idleFrom);
                bool more = false;
                for (int i = 0; i < 300 && !more; ++i)
                {
                    std::this_thread::yield();
                    more = q.written.load(std::memory_order_acquire) != at;
                }
                if (!more)
                {
                    std::unique_lock<std::mutex> lock(q.mutex);
                    q.workerSleeps.store(1, std::memory_order_seq_cst);
                    while (q.written.load(std::memory_order_seq_cst) == at)
                        q.wake.wait_for(lock, std::chrono::milliseconds(20));
                    q.workerSleeps.store(0, std::memory_order_seq_cst);
                }
                busySince = nowNs();
            }
            const Record *r = reinterpret_cast<const Record *>(q.ring + (at & (kRing - 1u)));
            const uint8_t *data = reinterpret_cast<const uint8_t *>(r + 1);
            switch (r->kind)
            {
            case Kind::Vif1:
                q.memory->processVIF1Data(data, r->size);
                q.arbiter->drain();
                break;
            case Kind::Gif:
                q.arbiter->submit(static_cast<GifPathId>(r->info & 0xFFu), data, r->size, (r->info & 0x100u) != 0u);
                q.arbiter->drain();
                break;
            case Kind::Reset:
                resetVif(*q.memory);
                break;
            case Kind::Code:
                bumpCode(*q.memory);
                break;
            case Kind::Display:
            {
                std::lock_guard<std::mutex> lock(q.present);
                std::memcpy(&q.shown, data, sizeof(Display));
                if (r->info)
                    q.flipsDone.fetch_add(1, std::memory_order_release);
                break;
            }
            default:
                break;
            }
            at += r->total;
            q.done.store(at, std::memory_order_seq_cst);
            if (q.waiters.load(std::memory_order_seq_cst))
            {
                std::lock_guard<std::mutex> lock(q.mutex);
                q.idle.notify_all();
            }
        }
    }

    // What processVIF1Data does for the worker besides decoding (a member of PS2Memory can reach its state)
    enum class Task { None, Attach, Reset, Code };
    static thread_local Task t_task = Task::None;
    static PS2Memory *g_attachFrom = nullptr;
    static void resetVif(PS2Memory &memory) { t_task = Task::Reset; memory.processVIF1Data(static_cast<const uint8_t *>(nullptr), 0u); t_task = Task::None; }
    static void bumpCode(PS2Memory &memory) { t_task = Task::Code; memory.processVIF1Data(static_cast<const uint8_t *>(nullptr), 0u); t_task = Task::None; }

    void start(PS2Memory &memory, VU1Interpreter &vu1, GS &gs, GifArbiter &arbiter)
    {
        const char *off = std::getenv("PS2X_VU_THREAD");
        if (active() || (off && *off == '0') || ps2_gsdump::active())
            return;
        Worker &q = w();
        q.ring = static_cast<uint8_t *>(std::aligned_alloc(64, kRing));
        if (!q.ring)
            return;
        q.owner = &memory;
        q.arbiter = &arbiter;
        q.gs = &gs;
        q.memory = new PS2Memory;
        ps2SetScratchpadHostPtr(memory.getScratchpad()); // the constructor cleared it
        g_attachFrom = &memory;
        t_task = Task::Attach;
        q.memory->processVIF1Data(static_cast<const uint8_t *>(nullptr), 0u);
        t_task = Task::None;
        q.memory->setGifArbiter(&arbiter);
        PS2Memory *own = q.memory;
        VU1Interpreter *vu = &vu1;
        GS *out = &gs;
        own->setVu1MscalCallback([own, vu, out](uint32_t startPC, uint32_t top, uint32_t itop)
                                 { vu->execute(own->getVU1Code(), PS2_VU1_CODE_SIZE, own->getVU1Data(), PS2_VU1_DATA_SIZE, *out, own, startPC, top, itop, 65536); });
        own->setVu1MscntCallback([own, vu, out](uint32_t top, uint32_t itop)
                                 { vu->resume(own->getVU1Code(), PS2_VU1_CODE_SIZE, own->getVU1Data(), PS2_VU1_DATA_SIZE, *out, own, top, itop, 65536); });
        std::thread(run).detach();
        g_active.store(true, std::memory_order_release);
        std::fprintf(stderr, "[vuthread] VIF1, VU1 and the GIF paths run on their own thread\n");
    }
}
