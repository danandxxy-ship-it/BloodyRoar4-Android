// Included at the end of gs_cpu_backend.cpp. Multi-threaded software GS.
// The emulator thread only appends commands; one GS thread runs them in order, on the same 4 MB of GS memory the plain
// CPU backend owns ("m_inner"), which still does the rare things (lines, points, local->local and local->host copies).
// Draws are gathered in groups and rasterized by the GS thread plus helpers, one 16-line band each at a time.

#include "gs_fast_backend.h"
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#if defined(__linux__)
#include <pthread.h>
#endif
#include "gs_fast_raster.inl"
#include "gs_gpu.inl"
#if defined(GS_GPU)
#include "frame_interp.inl"
#endif

namespace gsfast
{
    struct Cmd
    {
        enum Kind : u8 { Draw, Clut, Transfer, Upload, Clear, Present, Sync } kind;
        u8 count = 0;
        u32 a = 0, b = 0;
    };

    struct PresentJob
    {
        GSPresentationRequest request;
        PresentationFrame frame;
        bool show = false; // straight to the window, nobody waits; the GS thread deletes the job
    };

    struct Chunk
    {
        std::vector<Cmd> cmds;
        std::vector<GSVertex> verts;
        std::vector<GSDrawState> states;
        std::vector<std::pair<GSTex0Reg, GSTexClutReg>> cluts;
        std::vector<GSTransferCommand> transfers;
        std::vector<u8> data;
        std::vector<std::pair<GSContext, u32>> clears;
        std::vector<PresentJob *> presents;
        u64 seq = 0;
        void clear()
        {
            cmds.clear();
            verts.clear();
            states.clear();
            cluts.clear();
            transfers.clear();
            data.clear();
            clears.clear();
            presents.clear();
        }
    };
}

class GSFastBackend final : public GSRasterBackend
{
    using u32 = uint32_t;
    using u64 = uint64_t;
    using u8 = uint8_t;
    using u16 = uint16_t;
    using Chunk = gsfast::Chunk;
    using Cmd = gsfast::Cmd;
    using PageSet = gsfast::PageSet;

public:
    GSFastBackend()
    {
        s_clutTable[0] = gsfast::layouts().l[GS_PSM_CT32].tab.data();
        s_clutTable[1] = gsfast::layouts().l[GS_PSM_CT16].tab.data();
        s_clutTable[2] = gsfast::layouts().l[GS_PSM_CT16S].tab.data();
        const char *env = std::getenv("PS2X_GS_THREADS");
        const int helpers = env ? std::max(0, std::atoi(env) - 1) : std::min<int>(3, std::max<int>(1, static_cast<int>(std::thread::hardware_concurrency()) - 2));
        m_cur = std::make_unique<Chunk>();
        for (int i = 0; i < helpers; ++i)
            m_helpers.emplace_back([this] { helperMain(); });
        m_thread = std::thread([this] { threadMain(); });
    }
    ~GSFastBackend() override
    {
        drain();
        {
            std::lock_guard<std::mutex> l(m_qMutex);
            m_quit = true;
        }
        m_qCv.notify_all();
        m_thread.join();
        {
            std::lock_guard<std::mutex> l(m_hMutex);
            m_hQuit = true;
        }
        m_hCv.notify_all();
        for (auto &t : m_helpers)
            t.join();
    }

    void Initialize(uint8_t *vram, uint32_t vramSize) override
    {
        drain();
        m_inner.Initialize(vram, vramSize);
        dropCaches();
    }
    void Reset() override
    {
        drain();
        m_inner.Reset();
        dropCaches();
    }
    void Submit(const GSPrimitiveBatch &batch) override
    {
        if (batch.vertexCount == 0u)
            return;
        ProdLock l(*this);
        Chunk &c = *m_cur;
        if (c.states.empty() || std::memcmp(&c.states.back(), &batch.state, sizeof(GSDrawState)) != 0)
            c.states.push_back(batch.state);
        push(Cmd::Draw, c.states.size() - 1u, c.verts.size(), batch.vertexCount);
        c.verts.insert(c.verts.end(), batch.vertices.begin(), batch.vertices.begin() + batch.vertexCount);
        if (c.cmds.size() >= 4096u)
            sendLocked();
    }
    // One GIF packet under one lock: the thread that holds it skips the lock at every primitive
    void hold(bool on)
    {
        if (on)
        {
            m_prodMutex.lock();
            m_holder.store(pthread_self(), std::memory_order_relaxed);
        }
        else
        {
            m_holder.store(pthread_t{}, std::memory_order_relaxed);
            m_prodMutex.unlock();
        }
    }
    struct ProdLock
    {
        GSFastBackend &b;
        const bool own;
        explicit ProdLock(GSFastBackend &backend) : b(backend), own(backend.m_holder.load(std::memory_order_relaxed) != pthread_self())
        {
            if (own)
                b.m_prodMutex.lock();
        }
        ~ProdLock()
        {
            if (own)
                b.m_prodMutex.unlock();
        }
        ProdLock(const ProdLock &) = delete;
    };

    void SubmitFast(const GSVertex *v, int count, const GSDrawState &state, bool stateChanged, bool shared)
    {
        ProdLock l(*this);
        Chunk &c = *m_cur;
        if (c.states.empty() || (stateChanged && std::memcmp(&c.states.back(), &state, sizeof(GSDrawState)) != 0))
            c.states.push_back(state);
        if (shared && c.verts.size() >= 2u)
        {
            push(Cmd::Draw, c.states.size() - 1u, c.verts.size() - 2u, static_cast<u8>(count));
            c.verts.push_back(v[2]);
        }
        else
        {
            push(Cmd::Draw, c.states.size() - 1u, c.verts.size(), static_cast<u8>(count));
            c.verts.insert(c.verts.end(), v, v + count);
        }
        if (c.cmds.size() >= 4096u)
            sendLocked();
    }
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
    {
        if (tex0.cld == 0u || tex0.cld > 5u)
            return;
        ProdLock l(*this);
        m_cur->cluts.emplace_back(tex0, texclut);
        push(Cmd::Clut, m_cur->cluts.size() - 1u);
    }
    void BeginTransfer(const GSTransferCommand &command) override
    {
        {
            ProdLock l(*this);
            m_cur->transfers.push_back(command);
            push(Cmd::Transfer, m_cur->transfers.size() - 1u);
        }
        if (command.direction == 1u)
            drain();
    }
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
    {
        if (!data || !sizeBytes)
            return;
        ProdLock l(*this);
        push(Cmd::Upload, m_cur->data.size(), sizeBytes);
        m_cur->data.insert(m_cur->data.end(), data, data + sizeBytes);
        if (m_cur->data.size() > (4u << 20))
            sendLocked();
    }
    void Flush() override
    {
        ProdLock l(*this);
        sendLocked();
    }
    void TextureFlush() override {}
    void Sync(GSSyncReason reason) override
    {
        if (reason != GSSyncReason::Finish && reason != GSSyncReason::Presentation)
            drain();
    }
    PresentationFrame Present(const GSPresentationRequest &request) override
    {
#if defined(GS_GPU)
        if (gsgpu::pictures().active)
        {
            ProdLock l(*this);
            m_cur->presents.push_back(new gsfast::PresentJob{request, {}, true});
            push(Cmd::Present, m_cur->presents.size() - 1u);
            sendLocked();
            return {};
        }
#endif
        gsfast::PresentJob job{request, {}};
        u64 seq;
        {
            ProdLock l(*this);
            m_cur->presents.push_back(&job);
            push(Cmd::Present, m_cur->presents.size() - 1u);
            seq = sendLocked();
        }
        waitFor(seq);
        return std::move(job.frame);
    }
    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
    {
        ProdLock l(*this);
        m_cur->clears.emplace_back(context, rgba);
        push(Cmd::Clear, m_cur->clears.size() - 1u);
        return true;
    }
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
    {
        drain();
        return m_inner.ConsumeLocalToHostBytes(dst, maxBytes);
    }
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
    {
        const_cast<GSFastBackend *>(this)->drain();
        return m_inner.ReadVram(psm, base, bw, x, y);
    }
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
    {
        drain();
        m_inner.WriteVram(psm, base, bw, x, y, value);
        PageSet set;
        gsfast::addPages(set, psm, base, bw, static_cast<int>(x), static_cast<int>(y), static_cast<int>(x), static_cast<int>(y));
        dirty(set);
#if defined(GS_GPU)
        for (auto &t : m_targets)
            minus(t->valid, set);
#endif
    }
    void SnapshotVram(std::vector<uint8_t> &out) const override
    {
        const_cast<GSFastBackend *>(this)->drain();
        m_inner.SnapshotVram(out);
    }
    GSTransferSnapshot GetTransferSnapshot() const override { return m_inner.GetTransferSnapshot(); }

    // tools/gstest
    bool testLoad(const void *head, bool drop = true);
    void testRun(const Chunk &c) { gpuStart(); run(c); }
    void testReport() { std::cerr << "groups " << m_statGroups << " slow " << m_statSlow << " decodes " << m_statDecodes
#if defined(GS_GPU)
        << " readbacks " << m_statReadback << " pages loaded " << m_statLoad << " atlas " << m_statAtlas << " copies " << m_statCopy << " waits " << m_statWait << " glerror " << (m_gpu ? glGetError() : 0)
#endif
        << "\nupload " << m_time[TUpload] * 1000 << " texture " << m_time[TTexture] * 1000 << " state(with texture) " << m_time[TState] * 1000 << " wait " << m_time[TWait] * 1000 << " ms"
#if defined(GS_GPU)
        << " gpu " << m_gpuTime * 1000
#endif
        << std::endl;
#if defined(GS_GPU)
        m_gpuTime = 0.0;
#endif
        std::fill(m_time, m_time + TKinds, 0.0); }

private:
    // ---- emulator side -------------------------------------------------------------------------------------------
    void push(Cmd::Kind kind, size_t a, size_t b = 0, u8 count = 0)
    {
        Cmd cmd{kind};
        cmd.count = count;
        cmd.a = static_cast<u32>(a);
        cmd.b = static_cast<u32>(b);
        m_cur->cmds.push_back(cmd);
    }
    u64 sendLocked()
    {
        if (m_cur->cmds.empty())
            return m_sent;
        std::unique_lock<std::mutex> l(m_qMutex);
        // The game may run ahead of the drawing by a few chunks only.
        m_doneCv.wait(l, [&] { return m_queue.size() < 24u; });
        m_cur->seq = ++m_sent;
        m_queue.push_back(std::move(m_cur));
        if (m_free.empty())
            m_cur = std::make_unique<Chunk>();
        else
        {
            m_cur = std::move(m_free.back());
            m_free.pop_back();
        }
        l.unlock();
        m_qCv.notify_one();
        return m_sent;
    }
    void waitFor(u64 seq)
    {
        std::unique_lock<std::mutex> l(m_qMutex);
        m_doneCv.wait(l, [&] { return m_done >= seq; });
    }
    void drain()
    {
        u64 seq;
        {
            ProdLock l(*this);
            push(Cmd::Sync, 0);
            seq = sendLocked();
        }
        waitFor(seq);
    }

    // ---- GS thread -----------------------------------------------------------------------------------------------
    void threadMain()
    {
#if defined(__linux__)
        pthread_setname_np(pthread_self(), "GS");
#endif
#if !defined(GSTEST)
        gpuStart();
#endif
        for (;;)
        {
            std::unique_ptr<Chunk> chunk;
            {
                std::unique_lock<std::mutex> l(m_qMutex);
                m_qCv.wait(l, [&] { return m_quit || !m_queue.empty(); });
                if (m_queue.empty())
                    return;
                chunk = std::move(m_queue.front());
                m_queue.pop_front();
            }
            const auto t0 = std::chrono::steady_clock::now();
            if (m_inner.m_vram)
            {
                record(*chunk);
                run(*chunk);
            }
            m_busy += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            stats();
            const u64 seq = chunk->seq;
            chunk->clear();
            {
                std::lock_guard<std::mutex> l(m_qMutex);
                m_done = seq;
                m_free.push_back(std::move(chunk));
            }
            m_doneCv.notify_all();
        }
    }

    // Tests: PS2X_GS_REC=<base>. When <base>.go appears, the GS memory and then every command for 60 pictures are written
    // to <base> (tools/gstest replays them); while <base>.null exists nothing is drawn (how fast is everything else?).
    FILE *m_rec = nullptr;
    int m_recLeft = 0;
    bool m_null = false;
    void record(const Chunk &c)
    {
        static const std::string base = readTraceEnv("PS2X_GS_REC");
        if (base.empty())
            return;
        if (!c.presents.empty())
        {
            auto exists = [](const std::string &n) { FILE *f = std::fopen(n.c_str(), "rb"); if (f) std::fclose(f); return f != nullptr; };
            m_null = exists(base + ".null");
            if (!m_rec && exists(base + ".go") && (m_rec = std::fopen(base.c_str(), "wb")))
            {
                std::remove((base + ".go").c_str());
                m_recLeft = 60;
                std::fwrite(m_inner.m_vram, 1, GSMem::MEMORY_SIZE, m_rec);
                std::fwrite(&m_inner.m_clut, sizeof(m_inner.m_clut), 1, m_rec);
                std::fwrite(&m_inner.m_clutCbp, sizeof(m_inner.m_clutCbp), 1, m_rec);
                std::fwrite(&m_inner.m_transfer, sizeof(m_inner.m_transfer), 1, m_rec);
                std::fwrite(&m_inner.m_transferState, sizeof(m_inner.m_transferState), 1, m_rec);
                return; // this chunk only ends the previous picture
            }
        }
        if (!m_rec)
            return;
        auto put = [&](const auto &v) { const u32 n = static_cast<u32>(v.size()); std::fwrite(&n, 4, 1, m_rec); if (n) std::fwrite(v.data(), sizeof(v[0]), n, m_rec); };
        put(c.cmds); put(c.verts); put(c.states); put(c.cluts); put(c.transfers); put(c.data); put(c.clears);
        std::vector<GSPresentationRequest> requests;
        for (const gsfast::PresentJob *j : c.presents)
            requests.push_back(j->request);
        put(requests);
        m_recLeft -= static_cast<int>(requests.size());
        if (m_recLeft <= 0)
        {
            std::fclose(m_rec);
            m_rec = nullptr;
            std::cerr << "[gs] recorded" << std::endl;
        }
    }

    void gpuStart()
    {
#if defined(GS_GPU)
        if (!m_gpuTried)
            m_gpu = gpuInit();
        m_gpuTried = true;
#endif
    }
    bool m_gpuTried = false;

    // Where the GS thread's time goes (log line [gs] and tools/gstest).
    enum { TUpload, TTexture, TState, TWait, TKinds };
    double m_time[TKinds]{};
    struct Timed
    {
        double &to;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~Timed() { to += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); }
    };

    void run(const Chunk &c)
    {
        m_lastState = UINT32_MAX;
#if defined(GS_GPU)
        m_prevV = nullptr;
#endif
        for (const Cmd &cmd : c.cmds)
        {
            switch (cmd.kind)
            {
            case Cmd::Draw:
                if (m_null)
                    break;
                if (m_gpu)
                    gpuDraw(cmd.a, c.states[cmd.a], c.verts.data() + cmd.b, cmd.count);
                else
                    draw(cmd.a, c.states[cmd.a], c.verts.data() + cmd.b, cmd.count);
                break;
            case Cmd::Clut:
            {
                const GSTex0Reg &t = c.cluts[cmd.a].first;
                const GSTexClutReg &x = c.cluts[cmd.a].second;
                PageSet set;
                gsfast::addPages(set, t.cpsm, t.cbp, t.csm ? std::max<u32>(x.cbw, 1u) : 1u, 0, 0, t.csm ? (x.cou << 4) + 255 : 15, t.csm ? x.cov : 15);
                if (m_gpu)
                    toMemory(set);
                else if (set.hits(m_written))
                    flushGroup();
                m_inner.m_texturePageCache.Invalidate();
                const std::array<uint16_t, 512> before = m_inner.m_clut;
                m_inner.LoadClut(t, x);
                if (before != m_inner.m_clut)
                    ++m_clutVersion;
                m_lastState = UINT32_MAX;
                break;
            }
            case Cmd::Transfer:
            {
                const GSTransferCommand &t = c.transfers[cmd.a];
                PageSet set;
                if (t.trxreg.rrw && t.trxreg.rrh && t.direction != 1u)
                    gsfast::addPages(set, t.bitbltbuf.dpsm, t.bitbltbuf.dbp, std::max<u32>(t.bitbltbuf.dbw, 1u), t.trxpos.dsax, t.trxpos.dsay,
                                     t.trxpos.dsax + t.trxreg.rrw - 1, t.trxpos.dsay + t.trxreg.rrh - 1);
                if (m_gpu)
                {
                    if (t.direction != 0u)
                        allToMemory();
                    cpuWrites(set);
                }
                else if (t.direction != 0u || set.hits(m_written))
                    flushGroup();
                m_inner.BeginTransfer(t);
                dirty(set);
                m_lastState = UINT32_MAX;
                break;
            }
            case Cmd::Upload:
            {
                Timed t{m_time[TUpload]};
                upload(c.data.data() + cmd.a, cmd.b);
            }
                break;
            case Cmd::Clear:
            {
                flushGroup();
                allToMemory();
                const GSContext &x = c.clears[cmd.a].first;
#if defined(GS_GPU)
                for (auto &t : m_targets)
                    t->valid = PageSet{};
#endif
                m_inner.ClearFramebuffer(x, c.clears[cmd.a].second);
                dirtyTarget(x);
                break;
            }
            case Cmd::Present:
                flushGroup();
            {
                gsfast::PresentJob &job = *c.presents[cmd.a];
                if (!m_gpu || !gpuPresent(job.request, job.frame, job.show))
                {
                    allToMemory();
                    job.frame = m_inner.PresentFromLocalMemory(job.request);
                    if (job.show)
                        showPixels(job.frame);
                }
                if (job.show)
                    delete &job;
            }
                break;
            case Cmd::Sync:
                flushGroup();
                allToMemory();
                break;
            }
        }
        if (!m_gpu)
            flushGroup();
    }

    void stats()
    {
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - m_statStart).count();
        if (secs < 5.0)
            return;
        if (m_statPrims)
            std::cerr << "[gs] busy=" << static_cast<int>(m_busy / secs * 100.0) << "% prims/s=" << static_cast<u64>(m_statPrims / secs)
                      << " slow/s=" << static_cast<u64>(m_statSlow / secs) << " groups/s=" << static_cast<u64>(m_statGroups / secs)
                      << " serial/s=" << static_cast<u64>(m_statSerial / secs) << " decodes/s=" << static_cast<u64>(m_statDecodes / secs)
#if defined(GS_GPU)
                      << " ms/s{upload=" << static_cast<int>(m_time[TUpload] / secs * 1000) << " texture=" << static_cast<int>(m_time[TTexture] / secs * 1000) << " state=" << static_cast<int>(m_time[TState] / secs * 1000) << " wait=" << static_cast<int>(m_time[TWait] / secs * 1000) << "}"
                      << " gputime=" << static_cast<int>(m_gpuTime / secs * 1000) << " gpu{readback=" << m_statReadback << " pages=" << m_statLoad << " atlas=" << m_statAtlas << " copy=" << m_statCopy << " wait=" << m_statWait << "}"
#endif
                      << " Mtexel/s=" << m_statDecoded / secs / 1.0e6 << " uploadMB/s=" << m_statUpload / secs / 1.0e6 << " textures=" << m_textures.size() << std::endl;
        m_statStart = now;
#if defined(GS_GPU)
        std::fill(m_time, m_time + TKinds, 0.0);
        m_gpuTime = 0.0;
        m_statReadback = m_statLoad = m_statAtlas = m_statCopy = m_statWait = 0;
#endif
        m_busy = 0.0;
        m_statPrims = m_statSlow = m_statGroups = m_statSerial = m_statDecodes = m_statDecoded = m_statUpload = 0;
    }

    void dirty(const PageSet &set)
    {
        set.each([&](u32 p) { m_hashValid[p] = false; });
        ++m_vramVersion;
    }
    void dirtyTarget(const GSContext &c)
    {
        PageSet set;
        const u32 bw = std::max<u32>(c.frame.fbw, 1u);
        gsfast::addPages(set, c.frame.psm, c.frame.fbp << 5, bw, c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1);
        gsfast::addPages(set, c.zbuf.psm, c.zbuf.zbp << 5, bw, c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1);
        dirty(set);
        m_lastState = UINT32_MAX;
    }
    void dropCaches()
    {
        m_textures.clear();
        m_textureBytes = 0;
#if defined(GS_GPU)
        for (auto &t : m_targets)
            t->valid = PageSet{};
        m_owner.fill(nullptr);
#endif
        m_hashValid.fill(false);
        ++m_vramVersion;
        ++m_clutVersion;
    }

    // Same result as GSCpuBackend::UploadImage, a row at a time.
    void upload(const uint8_t *data, uint32_t size)
    {
        using namespace gsfast;
        m_statUpload += size;
        GSTransferSnapshot &st = m_inner.m_transferState;
        const GSTransferCommand &t = m_inner.m_transfer;
        const u32 rrw = t.trxreg.rrw;
        if (st.direction != 0u || !rrw || !t.trxreg.rrh || !st.totalPixels)
            return;
        const u32 psm = t.bitbltbuf.dpsm & 63u;
        const Layout &l = layouts().l[psm];
        if (!l.pw)
            return;
        const u32 bpp = psm == GS_PSM_T8H                                  ? 8u
                        : (psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)       ? 4u
                        : (psm == GS_PSM_CT24 || psm == GS_PSM_Z24)        ? 24u
                                                                           : l.bits;
        PageSet set;
        addPages(set, psm, t.bitbltbuf.dbp, std::max<u32>(t.bitbltbuf.dbw, 1u), t.trxpos.dsax, t.trxpos.dsay, t.trxpos.dsax + rrw - 1, t.trxpos.dsay + t.trxreg.rrh - 1);
        cpuWrites(set);
        u8 *vram = m_inner.m_vram;
        u32 *v32 = reinterpret_cast<u32 *>(vram);
        u16 *v16 = reinterpret_cast<u16 *>(vram);
        const u32 unitMask = static_cast<u32>(GSMem::MEMORY_SIZE * 8u / l.bits) - 1u;
        const u32 base = t.bitbltbuf.dbp * (l.pixels / 32u), bw = std::max<u32>(t.bitbltbuf.dbw, 1u);
        u32 left = std::min<u32>(st.totalPixels - st.copiedPixels, static_cast<u32>(static_cast<u64>(size) * 8u / bpp));
        u32 nib = 0; // pixel index in data, for the 4-bit formats
        while (left)
        {
            const u32 col = st.copiedPixels % rrw, y = t.trxpos.dsay + st.copiedPixels / rrw;
            u32 n = std::min(left, rrw - col), x = t.trxpos.dsax + col;
            const u16 *row = l.row(y);
            const u32 pr = l.pageRow(bw, y);
            left -= n;
            st.copiedPixels += n;
            while (n)
            {
                const u32 m = std::min(n, l.pw - (x & (l.pw - 1u)));
                const u16 *o = row + (x & (l.pw - 1u));
                const u32 pb = base + (pr + x / l.pw) * l.pixels;
                switch (psm)
                {
                case GS_PSM_CT32:
                case GS_PSM_Z32:
                    for (u32 i = 0; i < m; ++i)
                        std::memcpy(&v32[(pb + o[i]) & unitMask], data + i * 4u, 4u);
                    data += m * 4u;
                    break;
                case GS_PSM_CT24:
                case GS_PSM_Z24:
                    for (u32 i = 0; i < m; ++i)
                    {
                        u32 &d = v32[(pb + o[i]) & unitMask];
                        d = (d & 0xFF000000u) | data[i * 3u] | (static_cast<u32>(data[i * 3u + 1u]) << 8) | (static_cast<u32>(data[i * 3u + 2u]) << 16);
                    }
                    data += m * 3u;
                    break;
                case GS_PSM_CT16:
                case GS_PSM_CT16S:
                case GS_PSM_Z16:
                case GS_PSM_Z16S:
                    for (u32 i = 0; i < m; ++i)
                        std::memcpy(&v16[(pb + o[i]) & unitMask], data + i * 2u, 2u);
                    data += m * 2u;
                    break;
                case GS_PSM_T8:
                    for (u32 i = 0; i < m; ++i)
                        vram[(pb + o[i]) & unitMask] = data[i];
                    data += m;
                    break;
                case GS_PSM_T8H:
                    for (u32 i = 0; i < m; ++i)
                        vram[((pb + o[i]) & unitMask) * 4u + 3u] = data[i];
                    data += m;
                    break;
                default:
                    for (u32 i = 0; i < m; ++i, ++nib)
                    {
                        const u32 v = (data[nib >> 1] >> ((nib & 1u) * 4u)) & 15u;
                        const u32 a = (pb + o[i]) & unitMask;
                        u8 *d = psm == GS_PSM_T4 ? vram + (a >> 1) : vram + a * 4u + 3u;
                        const bool high = psm == GS_PSM_T4 ? (a & 1u) != 0u : psm == GS_PSM_T4HH;
                        *d = static_cast<u8>(high ? ((*d & 0x0Fu) | (v << 4)) : ((*d & 0xF0u) | v));
                    }
                    break;
                }
                x += m;
                n -= m;
            }
        }
        if (st.copiedPixels >= st.totalPixels)
        {
            st.direction = 3u;
            st.totalPixels = 0u;
        }
        else
        {
            st.x = t.trxpos.dsax + st.copiedPixels % rrw;
            st.y = t.trxpos.dsay + st.copiedPixels / rrw;
        }
        dirty(set);
        m_lastState = UINT32_MAX;
    }

    // ---- state and textures --------------------------------------------------------------------------------------
    // Hashes of a page's 32 blocks of 256 bytes
    const u64 *blockHashes(u32 page)
    {
        u64 *out = &m_hash[page * 32u];
        if (!m_hashValid[page])
        {
            const u64 *w = reinterpret_cast<const u64 *>(m_inner.m_vram + page * 8192u);
            for (int b = 0; b < 32; ++b, w += 32)
            {
                u64 h0 = 0x9E3779B97F4A7C15ull, h1 = 0xC2B2AE3D27D4EB4Full;
                for (int i = 0; i < 32; i += 2)
                {
                    h0 = (h0 ^ w[i]) * 0x9FB21C651E98DF25ull;
                    h1 = (h1 ^ w[i + 1]) * 0xD6E8FEB86659FD93ull;
                    h0 ^= h0 >> 29;
                    h1 ^= h1 >> 31;
                }
                out[b] = h0 ^ (h1 * 31u);
            }
            m_hashValid[page] = true;
        }
        return out;
    }
    void palette(const GSDrawState &gs, const GSTex0Reg &t, u32 count, u32 *out)
    {
        const u16 *clut = m_inner.m_clut.data();
        if (t.cpsm == GS_PSM_CT32)
        {
            const u32 base = (t.csa & 15u) << 4;
            if (count == 256u && t.csm == 0u)
                for (u32 i = 0; i < 256u; ++i)
                {
                    const u32 at = std::min((i & 0xF0u) + base, 240u) + (i & 15u);
                    out[i] = clut[at] | (static_cast<u32>(clut[at + 256u]) << 16);
                }
            else
                for (u32 i = 0; i < count; ++i)
                {
                    const u32 at = (base + i) & 255u;
                    out[i] = clut[at] | (static_cast<u32>(clut[at + 256u]) << 16);
                }
            return;
        }
        for (u32 i = 0; i < count; ++i)
            out[i] = m_inner.LookupCLUT(gs, static_cast<u8>(i), t.cpsm, t.csm, t.csa, t.psm);
    }

    // Decoded copy of a texture, found by content: parameters + palette + the memory pages it covers.
    std::shared_ptr<gsfast::Texture> texture(const GSDrawState &gs, u32 w, u32 h, const PageSet &pages)
    {
        using namespace gsfast;
        const GSTex0Reg &t = gs.context.tex0;
        const bool indexed = isFourBitIndexedPsm(t.psm) || isEightBitIndexedPsm(t.psm);
        // The same texture as a moment ago, with neither memory nor palette changed since
        const u64 memoA = t.tbp0 | (static_cast<u64>(t.tbw) << 16) | (static_cast<u64>(t.psm) << 24) | (static_cast<u64>(w) << 32) | (static_cast<u64>(h) << 48);
        const u64 memoB = (indexed ? t.cpsm | (static_cast<u64>(t.csm) << 8) | (static_cast<u64>(t.csa) << 16) : 0u) |
                          (static_cast<u64>(gs.texa.ta0) << 24) | (static_cast<u64>(gs.texa.ta1) << 32) | (static_cast<u64>(gs.texa.aem ? 1 : 0) << 40);
        Memo &memo = m_memo[((memoA ^ (memoA >> 29) ^ memoB * 31u) * 0x9FB21C651E98DF25ull) >> 57];
        const u32 clutVersion = indexed ? m_clutVersion : 0u;
        if (memo.tex && memo.a == memoA && memo.b == memoB && memo.vram == m_vramVersion && memo.clut == clutVersion)
        {
            memo.tex->lastUse = ++m_useClock;
            return memo.tex;
        }
        u32 palette[256];
        u64 key = 0x84222325CBF29CE4ull;
        auto mix = [&](u64 v)
        {
            key = (key ^ v) * 0x9FB21C651E98DF25ull;
            key ^= key >> 32;
        };
        if (indexed)
        {
            const u32 count = isFourBitIndexedPsm(t.psm) ? 16u : 256u;
            this->palette(gs, t, count, palette);
            for (u32 i = 0; i < count; i += 2u)
                mix(palette[i] | (static_cast<u64>(palette[i + 1u]) << 32));
        }
        else
            mix(gs.texa.ta0 | (gs.texa.ta1 << 8) | (gs.texa.aem ? 65536u : 0u));
        // Not where it is: Bloody Roar 4 uploads the same textures to other addresses every frame
        mix((static_cast<u64>(t.psm) << 24) | (static_cast<u64>(w) << 32) | (static_cast<u64>(h) << 48));
        (void)pages;
        {
            // Only the blocks it covers: what else lies in those pages may change all the time
            const Layout &l = layouts().l[t.psm & 63u];
            const u32 bw = l.bits == 32u ? 8u : l.bits == 4u ? 32u : 16u, bh = l.bits == 32u || l.bits == 16u ? 8u : 16u;
            const u32 base = t.tbp0 * (l.pixels / 32u), perBlock = l.pixels / 32u;
            for (u32 y = 0; y < h; y += bh)
            {
                const u16 *row = l.row(y);
                const u32 pr = l.pageRow(t.tbw, y);
                for (u32 x = 0; x < w; x += bw)
                {
                    const u32 block = ((base + (pr + x / l.pw) * l.pixels + row[x & (l.pw - 1u)]) / perBlock) & 16383u;
                    mix(blockHashes(block >> 5)[block & 31u]);
                }
            }
        }
        const auto remember = [&](const std::shared_ptr<Texture> &found)
        {
            memo.a = memoA;
            memo.b = memoB;
            memo.vram = m_vramVersion;
            memo.clut = clutVersion;
            memo.tex = found;
        };

        const auto it = m_textures.find(key);
        if (it != m_textures.end())
        {
            it->second->lastUse = ++m_useClock;
            remember(it->second);
            return it->second;
        }
        if (m_textureBytes > (96u << 20))
        {
            const u64 limit = m_useClock > 400u ? m_useClock - 400u : 0u;
            for (auto e = m_textures.begin(); e != m_textures.end();)
            {
                if (e->second->lastUse < limit)
                {
                    m_textureBytes -= e->second->texels.size() * 4u;
                    e = m_textures.erase(e);
                }
                else
                    ++e;
            }
        }
#if defined(GSTEST)
        if (std::getenv("GSTEXLOG"))
        {
            u64 pk = 0; for (u32 i = 0; indexed && i < (isFourBitIndexedPsm(t.psm) ? 16u : 256u); ++i) pk = pk * 1000003u + palette[i];
            std::printf("TEX psm %x tbp %x tbw %u %ux%u wrap %x pal %016llx\n", t.psm, t.tbp0, t.tbw, w, h, static_cast<u32>(gs.context.clamp & 15), static_cast<unsigned long long>(pk));
        }
#endif
        auto tex = std::make_shared<Texture>();
        tex->texels.resize(static_cast<size_t>(w) * h);
        tex->lastUse = ++m_useClock;
        ++m_statDecodes;
        m_statDecoded += tex->texels.size();
        m_textureBytes += tex->texels.size() * 4u;
        const Layout &l = layouts().l[t.psm & 63u];
        const u8 *vram = m_inner.m_vram;
        const u32 *v32 = reinterpret_cast<const u32 *>(vram);
        const u16 *v16 = reinterpret_cast<const u16 *>(vram);
        const u32 mask = static_cast<u32>(GSMem::MEMORY_SIZE * 8u / l.bits) - 1u, base = t.tbp0 * (l.pixels / 32u);
        u32 *out = tex->texels.data();
        for (u32 y = 0; y < h; ++y)
        {
            const u16 *row = l.row(y);
            const u32 pr = l.pageRow(t.tbw, y);
            for (u32 x = 0; x < w; x += l.pw)
            {
                const u32 n = std::min(l.pw, w - x), pb = base + (pr + x / l.pw) * l.pixels;
                switch (t.psm)
                {
                case GS_PSM_CT32:
                case GS_PSM_Z32:
                    for (u32 i = 0; i < n; ++i)
                        out[i] = v32[(pb + row[i]) & mask];
                    break;
                case GS_PSM_CT24:
                case GS_PSM_Z24:
                    for (u32 i = 0; i < n; ++i)
                    {
                        const u32 c = v32[(pb + row[i]) & mask] & 0xFFFFFFu;
                        out[i] = c | ((gs.texa.aem && !c) ? 0u : static_cast<u32>(gs.texa.ta0) << 24);
                    }
                    break;
                case GS_PSM_T8:
                    for (u32 i = 0; i < n; ++i)
                        out[i] = palette[vram[(pb + row[i]) & mask]];
                    break;
                case GS_PSM_T8H:
                    for (u32 i = 0; i < n; ++i)
                        out[i] = palette[v32[(pb + row[i]) & mask] >> 24];
                    break;
                case GS_PSM_T4:
                    for (u32 i = 0; i < n; ++i)
                    {
                        const u32 a = (pb + row[i]) & mask;
                        out[i] = palette[(vram[a >> 1] >> ((a & 1u) * 4u)) & 15u];
                    }
                    break;
                case GS_PSM_T4HL:
                    for (u32 i = 0; i < n; ++i)
                        out[i] = palette[(v32[(pb + row[i]) & mask] >> 24) & 15u];
                    break;
                case GS_PSM_T4HH:
                    for (u32 i = 0; i < n; ++i)
                        out[i] = palette[v32[(pb + row[i]) & mask] >> 28];
                    break;
                default:
                    for (u32 i = 0; i < n; ++i)
                        out[i] = applyTexa(gs.texa, GS_PSM_CT16, Rgba5551ToRgba8888(v16[(pb + row[i]) & mask]));
                    break;
                }
                out += n;
            }
        }
        m_textures.emplace(key, tex);
        remember(tex);
        return tex;
    }

    static u32 axisSize(u8 mode, u32 size, u32 mn, u32 mx)
    {
        return mode == 2u ? std::max(mn, mx) + 1u : mode == 3u ? (mn | mx) + 1u : size;
    }

    static bool resolveState(const GSDrawState &gs, gsfast::State &s)
    {
        using namespace gsfast;
        s.gs = gs;
        const GSContext &c = gs.context;
        const GSPrimType type = gs.prim.type;
        if (type != GS_PRIM_TRIANGLE && type != GS_PRIM_TRISTRIP && type != GS_PRIM_TRIFAN && type != GS_PRIM_SPRITE)
            return false;
        s.fpsm = c.frame.psm & 63u;
        s.zpsm = c.zbuf.psm & 63u;
        s.fl = &layouts().l[s.fpsm];
        s.zl = &layouts().l[s.zpsm];
        auto usable = [](u32 p)
        {
            return p == GS_PSM_CT32 || p == GS_PSM_CT24 || p == GS_PSM_CT16 || p == GS_PSM_CT16S || p == GS_PSM_Z32 || p == GS_PSM_Z24 || p == GS_PSM_Z16 || p == GS_PSM_Z16S;
        };
        s.ztst = static_cast<u8>((c.test >> 17) & 3u);
        s.zwrite = !c.zbuf.zmask;
        if (!usable(s.fpsm) || (gs.prim.tme && !layouts().l[c.tex0.psm & 63u].pw))
            return false;
        if (!usable(s.zpsm))
        {
            if (s.ztst >= 2u || s.zwrite)
                return false;
            s.zl = s.fl;
        }
        s.fbw = std::max<u32>(c.frame.fbw, 1u);
        s.fbase = c.frame.fbp * s.fl->pixels;
        s.zbase = c.zbuf.zbp * s.zl->pixels;
        s.f16 = s.fl->bits == 16u;
        s.z16 = s.zl->bits == 16u;
        s.zmax = s.z16 ? 0xFFFFu : (s.zpsm == GS_PSM_Z24 || s.zpsm == GS_PSM_CT24) ? 0xFFFFFFu : 0xFFFFFFFFu;
        s.atst = (c.test & 1u) ? static_cast<u8>((c.test >> 1) & 7u) : u8(1);
        s.aref = static_cast<u8>((c.test >> 4) & 255u);
        s.afail = static_cast<u8>((c.test >> 12) & 3u);
        const bool rgb24 = s.fpsm == GS_PSM_CT24 || s.fpsm == GS_PSM_Z24;
        s.date = ((c.test >> 14) & 1u) && !rgb24;
        s.datm = (c.test >> 15) & 1u;
        s.blend = gs.prim.abe;
        s.pabe = gs.pabe;
        s.wrapColor = (gs.colclamp & 1u) == 0u;
        s.ba = c.alpha & 3u;
        s.bb = (c.alpha >> 2) & 3u;
        s.bc = (c.alpha >> 4) & 3u;
        s.bd = (c.alpha >> 6) & 3u;
        s.fix = static_cast<u8>((c.alpha >> 32) & 255u);
        if (s.bd == 0u && (s.ba == s.bb || (s.ba >= 2u && s.bb >= 2u)))
            s.blend = false; // plain source
        s.fba = (c.fba & 1u) && !rgb24;
        s.fbmsk = c.frame.fbmsk | (rgb24 ? 0xFF000000u : 0u);
        s.fwrite = s.fbmsk != 0xFFFFFFFFu;
        s.needDest = s.date || (s.fwrite && (s.blend || s.fbmsk != 0u || (s.atst != 1u && s.afail == 3u && s.fpsm == GS_PSM_CT32)));
        s.gouraud = gs.prim.iip && type != GS_PRIM_SPRITE;
        s.fog = gs.prim.fge;
        s.textured = gs.prim.tme;
        s.persp = s.textured && !gs.prim.fst && type != GS_PRIM_SPRITE;
        s.linear = gs.linearFilter;
        s.tfx = c.tex0.tfx;
        s.tcc = c.tex0.tcc;
        s.wrapU = c.clamp & 3u;
        s.wrapV = (c.clamp >> 2) & 3u;
        s.minU = (c.clamp >> 4) & 0x3FF;
        s.maxU = (c.clamp >> 14) & 0x3FF;
        s.minV = (c.clamp >> 24) & 0x3FF;
        s.maxV = (c.clamp >> 34) & 0x3FF;
        s.sizeU = gs.textureWidth;
        s.sizeV = gs.textureHeight;
        return true;
    }

    // ---- drawing -------------------------------------------------------------------------------------------------
    void changeState(u32 index, const GSDrawState &gs)
    {
        using namespace gsfast;
        const GSContext &c = gs.context;
        State s;
        m_lastState = index;
        m_curFeedback = false;
        m_curSupported = resolveState(gs, s);
        if (!m_curSupported)
            return;
        if (!m_states.empty())
        {
            const State &g = m_states.front();
            if (g.fbase != s.fbase || g.fbw != s.fbw || g.fpsm != s.fpsm || g.zbase != s.zbase || g.zpsm != s.zpsm)
                flushGroup();
        }
        if (s.textured)
        {
            const u32 w = axisSize(s.wrapU, gs.textureWidth, s.minU, s.maxU), h = axisSize(s.wrapV, gs.textureHeight, s.minV, s.maxV);
            PageSet pages, target;
            addPages(pages, c.tex0.psm, c.tex0.tbp0, c.tex0.tbw, 0, 0, static_cast<int>(w) - 1, static_cast<int>(h) - 1);
            if (pages.hits(m_written))
                flushGroup();
            s.tex = texture(gs, w, h, pages);
            s.texels = s.tex->texels.data();
            s.texW = w;
            addPages(target, s.fpsm, c.frame.fbp << 5, s.fbw, c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1);
            m_curFeedback = pages.hits(target);
        }
        m_lastState = index;
        m_states.push_back(std::move(s));
    }

    void draw(u32 index, const GSDrawState &gs, const GSVertex *v, int count)
    {
        using namespace gsfast;
        ++m_statPrims;
        const GSContext &c = gs.context;
        if (m_lastState != index)
            changeState(index, gs);
        if (!m_curSupported)
        {
            ++m_statSlow;
            flushGroup();
            GSPrimitiveBatch b{};
            b.vertexCount = static_cast<u8>(count);
            for (int i = 0; i < count; ++i)
                b.vertices[static_cast<size_t>(i)] = v[i];
            b.state = gs;
            m_inner.m_texturePageCache.Invalidate();
            m_inner.DrawPrimitive(b);
            dirtyTarget(c);
            return;
        }

        Prim p;
        const State &s = m_states.back();
        if (s.ztst == 0u || !(gs.prim.type == GS_PRIM_SPRITE ? setupSprite(p, s, v) : setupTriangle(p, s, v)))
            return;
        p.state = static_cast<u32>(m_states.size() - 1u);

        if (p.x0 < m_rx0 || p.y0 < m_ry0 || p.x1 > m_rx1 || p.y1 > m_ry1 || (s.zwrite && !m_zWritten))
        {
            m_rx0 = std::min(m_rx0, p.x0);
            m_ry0 = std::min(m_ry0, p.y0);
            m_rx1 = std::max(m_rx1, p.x1);
            m_ry1 = std::max(m_ry1, p.y1);
            m_zWritten |= s.zwrite;
            addPages(m_written, s.fpsm, c.frame.fbp << 5, s.fbw, m_rx0, m_ry0, m_rx1, m_ry1);
            if (m_zWritten)
                addPages(m_written, s.zpsm, c.zbuf.zbp << 5, s.fbw, m_rx0, m_ry0, m_rx1, m_ry1);
        }
        const u32 id = static_cast<u32>(m_group.size());
        m_group.push_back(p);
        const int b0 = p.y0 / kBand, b1 = p.y1 / kBand;
        for (int b = b0; b <= b1; ++b)
            m_bands[b].push_back(id);
        m_bandMin = std::min(m_bandMin, b0);
        m_bandMax = std::max(m_bandMax, b1);
        // A draw that samples what it draws on: the next primitive must see this one.
        if (m_curFeedback || m_group.size() >= 8192u)
            flushGroup();
    }

    void flushGroup()
    {
        if (m_gpu)
            return gpuFlush();
        if (!m_group.empty())
        {
            ++m_statGroups;
            const gsfast::State &f = m_states.front();
            PageSet fp, zp;
            for (const gsfast::State &s : m_states)
                if (s.zwrite || s.ztst >= 2u)
                {
                    gsfast::addPages(fp, f.fpsm, f.gs.context.frame.fbp << 5, f.fbw, m_rx0, m_ry0, m_rx1, m_ry1);
                    gsfast::addPages(zp, f.zpsm, f.gs.context.zbuf.zbp << 5, f.fbw, m_rx0, m_ry0, m_rx1, m_ry1);
                    break;
                }
            const size_t pixels = static_cast<size_t>(m_rx1 - m_rx0 + 1) * static_cast<size_t>(m_ry1 - m_ry0 + 1);
            m_nextBand.store(m_bandMin, std::memory_order_relaxed);
            if (fp.hits(zp)) // frame and depth share memory: strictly in order
            {
                ++m_statSerial;
                for (const gsfast::Prim &p : m_group)
                    gsfast::drawLines(m_inner.m_vram, m_states[p.state], p, p.y0, p.y1);
            }
            else if (m_helpers.empty() || m_bandMin == m_bandMax || pixels < 4096u)
            {
                ++m_statSerial;
                work();
            }
            else
            {
                {
                    std::lock_guard<std::mutex> l(m_hMutex);
                    ++m_hGen;
                    m_hActive = static_cast<int>(m_helpers.size());
                }
                m_hCv.notify_all();
                work();
                std::unique_lock<std::mutex> l(m_hMutex);
                m_hDone.wait(l, [&] { return m_hActive == 0; });
            }
            for (int b = m_bandMin; b <= m_bandMax; ++b)
                m_bands[b].clear();
            m_group.clear();
            dirty(m_written);
        }
        m_states.clear();
        m_written = PageSet{};
        m_zWritten = false;
        m_rx0 = m_ry0 = 4096;
        m_rx1 = m_ry1 = -1;
        m_bandMin = 1 << 20;
        m_bandMax = -1;
        m_lastState = UINT32_MAX;
    }

    void work()
    {
        for (;;)
        {
            const int b = m_nextBand.fetch_add(1, std::memory_order_relaxed);
            if (b > m_bandMax)
                return;
            const int top = b * gsfast::kBand, bottom = top + gsfast::kBand - 1;
            for (u32 id : m_bands[b])
            {
                const gsfast::Prim &p = m_group[id];
                gsfast::drawLines(m_inner.m_vram, m_states[p.state], p, std::max(p.y0, top), std::min(p.y1, bottom));
            }
        }
    }
    void helperMain()
    {
#if defined(__linux__)
        pthread_setname_np(pthread_self(), "GS-helper");
#endif
        u64 seen = 0;
        for (;;)
        {
            {
                std::unique_lock<std::mutex> l(m_hMutex);
                m_hCv.wait(l, [&] { return m_hQuit || m_hGen != seen; });
                if (m_hQuit)
                    return;
                seen = m_hGen;
            }
            work();
            std::lock_guard<std::mutex> l(m_hMutex);
            if (--m_hActive == 0)
                m_hDone.notify_one();
        }
    }

#include "gs_gpu_backend.inl"

    mutable GSCpuBackend m_inner;

    std::mutex m_prodMutex;
    std::atomic<pthread_t> m_holder{};
    std::unique_ptr<Chunk> m_cur;
    std::mutex m_qMutex;
    std::condition_variable m_qCv, m_doneCv;
    std::deque<std::unique_ptr<Chunk>> m_queue;
    std::vector<std::unique_ptr<Chunk>> m_free;
    u64 m_sent = 0, m_done = 0;
    bool m_quit = false;
    std::thread m_thread;

    u32 m_lastState = UINT32_MAX;
    bool m_curSupported = true, m_curFeedback = false;
    std::vector<gsfast::State> m_states;
    std::vector<gsfast::Prim> m_group;
    std::vector<u32> m_bands[2048 / gsfast::kBand];
    int m_bandMin = 1 << 20, m_bandMax = -1;
    PageSet m_written;
    bool m_zWritten = false;
    int m_rx0 = 4096, m_ry0 = 4096, m_rx1 = -1, m_ry1 = -1;

    struct Memo
    {
        u64 a = 0, b = 0;
        u32 vram = 0, clut = 0;
        std::shared_ptr<gsfast::Texture> tex;
    };
    std::array<Memo, 128> m_memo;
    u32 m_vramVersion = 1, m_clutVersion = 1;
    std::array<u64, 512 * 32> m_hash{};
    std::array<bool, 512> m_hashValid{};
    u64 m_useClock = 0;
    size_t m_textureBytes = 0;
    std::unordered_map<u64, std::shared_ptr<gsfast::Texture>> m_textures;

    std::vector<std::thread> m_helpers;
    std::mutex m_hMutex;
    std::condition_variable m_hCv, m_hDone;
    u64 m_hGen = 0;
    int m_hActive = 0;
    bool m_hQuit = false;
    std::atomic<int> m_nextBand{0};

    std::chrono::steady_clock::time_point m_statStart = std::chrono::steady_clock::now();
    double m_busy = 0.0;
    u64 m_drawnAtPicture = 0;
    u64 m_statPrims = 0, m_statSlow = 0, m_statGroups = 0, m_statSerial = 0, m_statDecodes = 0, m_statDecoded = 0, m_statUpload = 0;
};

// dst + (src - dst) * factor / 255 for R, G and B (rounded toward dst, as blendPresentationChannel); alpha becomes 255
static void gsBlendRow(uint8_t *dst, const uint8_t *src, uint32_t width, bool sourceAlpha, uint32_t alpha)
{
    uint32_t x = 0;
#if defined(__aarch64__)
    for (; x + 8u <= width; x += 8u)
    {
        const uint8x8x4_t s = vld4_u8(src + x * 4u);
        uint8x8x4_t d = vld4_u8(dst + x * 4u);
        const uint8x8_t f = sourceAlpha ? vqadd_u8(s.val[3], s.val[3]) : vdup_n_u8(static_cast<uint8_t>(alpha));
        for (int k = 0; k < 3; ++k)
        {
            const uint16x8_t p = vaddq_u16(vmull_u8(vabd_u8(s.val[k], d.val[k]), f), vdupq_n_u16(1));
            const uint8x8_t q = vshrn_n_u16(vsraq_n_u16(p, p, 8), 8);
            d.val[k] = vbsl_u8(vcge_u8(s.val[k], d.val[k]), vadd_u8(d.val[k], q), vsub_u8(d.val[k], q));
        }
        d.val[3] = vdup_n_u8(255);
        vst4_u8(dst + x * 4u, d);
    }
#endif
    for (; x < width; ++x)
    {
        const uint8_t *s = src + x * 4u;
        uint8_t *d = dst + x * 4u;
        const int f = sourceAlpha ? std::min(255, s[3] * 2) : static_cast<int>(alpha);
        for (int k = 0; k < 3; ++k)
            d[k] = static_cast<uint8_t>(d[k] + (s[k] - d[k]) * f / 255);
        d[3] = 255;
    }
}

static bool gsCopyFrameFast(const uint8_t *vram, uint32_t psm, uint32_t block, uint32_t fbw, uint32_t width, uint32_t height,
                            uint8_t *out, bool preserveAlpha, uint32_t originX, uint32_t originY)
{
    if (psm != GS_PSM_CT32 && psm != GS_PSM_CT24 && psm != GS_PSM_CT16 && psm != GS_PSM_CT16S)
        return false;
    const gsfast::Layout &l = gsfast::layouts().l[psm];
    const uint32_t *v32 = reinterpret_cast<const uint32_t *>(vram);
    const uint16_t *v16 = reinterpret_cast<const uint16_t *>(vram);
    const uint32_t mask = static_cast<uint32_t>(GSMem::MEMORY_SIZE * 8u / l.bits) - 1u, base = block * (l.pixels / 32u);
    const uint32_t orA = preserveAlpha && psm != GS_PSM_CT24 ? 0u : 0xFF000000u;
    for (uint32_t y = 0; y < height; ++y)
    {
        const uint16_t *row = l.row(originY + y);
        const uint32_t pr = l.pageRow(fbw, originY + y);
        uint32_t *dst = reinterpret_cast<uint32_t *>(out) + static_cast<size_t>(y) * kHostFrameWidth;
        uint32_t x = 0;
        // whole pages that do not wrap around the memory; 32-bit pixels lie in pairs
        for (; (originX & 63u) == 0u && x + 64u <= width; x += 64u)
        {
            const uint32_t page = base + (pr + ((originX + x) >> 6)) * l.pixels;
            if (page + l.pixels - 1u > mask)
                break;
            if (l.bits == 32u)
            {
                const uint32_t *s = v32 + page;
                const uint64_t orA2 = uint64_t(orA) << 32 | orA;
                for (uint32_t k = 0; k < 64u; k += 2)
                {
                    uint64_t two;
                    std::memcpy(&two, s + row[k], 8);
                    two |= orA2;
                    std::memcpy(dst + x + k, &two, 8);
                }
            }
            else
            {
                const uint16_t *s = v16 + page;
                uint16_t line[64];
                for (uint32_t k = 0; k < 64u; ++k)
                    line[k] = s[row[k]];
                for (uint32_t k = 0; k < 64u; ++k)
                {
                    const uint32_t c = line[k];
                    dst[x + k] = ((c & 31u) << 3 | (c & 0x1Cu) >> 2) | ((c & 0x3E0u) << 6 | (c & 0x380u) << 1) |
                                 ((c & 0x7C00u) << 9 | (c & 0x7000u) << 4) | (c & 0x8000u) << 16 | orA;
                }
            }
        }
        for (; x < width; ++x)
        {
            const uint32_t sx = originX + x, a = (base + (pr + (sx >> 6)) * l.pixels + row[sx & 63u]) & mask;
            if (l.bits == 32u)
                dst[x] = v32[a] | orA;
            else
            {
                const uint32_t c = v16[a], r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
                dst[x] = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | ((c & 0x8000u) ? 0x80000000u : 0u) | orA;
            }
        }
    }
    return true;
}

#if defined(GS_GPU)
// For the thread that owns the window (its own GL context is current): the newest picture as a texture. 0: none yet.
bool ps2xGsGpuActive() { return gsgpu::pictures().active; }
bool ps2xGsGpuPictureChanged()
{
    auto &pics = gsgpu::pictures();
    std::lock_guard<std::mutex> l(pics.m);
    return pics.shown >= 0 && pics.slot[pics.shown].changed;
}
uint32_t ps2xGsGpuPicture(int &w, int &h, int &texW, int &texH, uint64_t &serial, bool between, bool &made_between)
{
    static GLuint tex[6]{};
    static uint32_t made[6]{};
    static uint64_t shownKey = 0, beforeKey = 0;
    static const auto target = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    auto &pics = gsgpu::pictures();
    std::unique_lock<std::mutex> l(pics.m);
    bool fresh = false;
    if (pics.ready >= 0)
    {
        pics.before = pics.shown;
        beforeKey = shownKey;
        pics.shown = pics.ready;
        pics.ready = -1;
        shownKey = pics.serial;
        fresh = true;
    }
    const int i = pics.shown;
    if (i < 0)
        return 0;
    auto &s = pics.slot[i];
    if (s.sync != EGL_NO_SYNC_KHR)
    {
        pics.waitSync(pics.display, s.sync, 0); // the GPU waits, not this thread
        pics.destroySync(pics.display, s.sync);
        s.sync = EGL_NO_SYNC_KHR;
    }
    if (made[i] != s.made)
    {
        made[i] = s.made;
        glDeleteTextures(1, &tex[i]);
        glGenTextures(1, &tex[i]);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        target(GL_TEXTURE_2D, s.image);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    w = s.realW;
    h = s.realH;
    texW = s.w;
    texH = s.h;
    serial = shownKey;
    // 120 Hz: first the picture halfway from the last one to this one, at the next refresh this one
    const int j = pics.before;
    l.unlock();
    if (between && fresh && j >= 0 && made[j] == pics.slot[j].made)
    {
        const auto &o = pics.slot[j];
        if (o.w == s.w && o.h == s.h && o.realW == s.realW && o.realH == s.realH)
        {
            static ps2xinterp::Interp interp;
            if (const GLuint mid = interp.run(tex[j], beforeKey, tex[i], shownKey, w, h, texW, texH))
            {
                made_between = true;
                texW = w;
                texH = h;
                return mid;
            }
        }
    }
    return tex[i];
}
#endif

static const GSRasterBackend *s_fastBackend = nullptr;
std::unique_ptr<GSRasterBackend> createGsFastBackend()
{
    auto b = std::make_unique<GSFastBackend>();
    s_fastBackend = b.get();
    return b;
}
bool gsFastActive(const GSRasterBackend *backend) { return backend && backend == s_fastBackend; }
void gsFastHold(GSRasterBackend *backend, bool on) { static_cast<GSFastBackend *>(backend)->hold(on); }
void gsFastSubmit(GSRasterBackend *backend, const GSVertex *vertices, int count, const GSDrawState &state, bool stateChanged, bool shared)
{
    static_cast<GSFastBackend *>(backend)->SubmitFast(vertices, count, state, stateChanged, shared);
}
