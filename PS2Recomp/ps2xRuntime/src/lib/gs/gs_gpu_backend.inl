// Part of the body of GSFastBackend: the same commands, drawn by the GPU (see gs_gpu.inl).
#if defined(GS_GPU)
    using Target = gsgpu::Target;
    using Vertex = gsgpu::Vertex;
    static constexpr u32 kAtlas = 1024u, kLayers = 24u, kSegments = 4u;
    static constexpr u32 kBatchVerts = 60000u, kBatchIndices = 180000u, kBatchStates = 1000u;
    static constexpr size_t kVertBytes = 4u << 20, kIndexBytes = 1u << 20, kStateBytes = 1u << 20;

    struct Shelf { u32 y, h, x; };
    struct Layer { std::vector<Shelf> shelves; u32 top = 0, gen = 1; u64 lastUse = 0; };
    struct Slot { u32 layer = 0, gen = 0, x = 0, y = 0; };

    bool m_gpu = false;
    int m_scale = 1;
    EGLDisplay m_eglDisplay = EGL_NO_DISPLAY;
    EGLContext m_eglContext = EGL_NO_CONTEXT;
    GLuint m_program = 0, m_presentProgram = 0, m_atlas = 0, m_vao = 0, m_emptyVao = 0, m_buffers[3]{}, m_tempFbo = 0, m_copyTex = 0;
    int m_copyW = 0, m_copyH = 0;
    GLint m_uView = -1, m_uTargetSize = -1, m_pA = -1, m_pB = -1, m_pSize = -1, m_pMode = -1;
    u8 *m_mapped[3]{};
    size_t m_offset[3]{};
    u32 m_segment = 0;
    GLsync m_fences[kSegments]{};
    std::array<Layer, kLayers> m_layers;
    std::vector<std::unique_ptr<Target>> m_targets;
    std::array<Target *, 512> m_owner{};
    std::unordered_map<u64, GLuint> m_fbos;
    u64 m_gpuClock = 1;
    // the batch being gathered
    Target *m_bColor = nullptr, *m_bDepth = nullptr;
    GLuint m_bSource = 0;
    int m_bSourceW = 1, m_bSourceH = 1;
    GSScissorReg m_bScissor{};
    u32 m_nVerts = 0, m_nIndices = 0, m_nStates = 0;
    Vertex *m_vp = nullptr;
    u16 *m_ip = nullptr;
    u32 *m_sp = nullptr;
    gsfast::State m_gs;
    u32 m_stateId = 0;
    u16 m_prev[3]{};
    const GSVertex *m_prevV = nullptr;
    u32 m_prevState = UINT32_MAX;
    bool m_covered = false;
    bool m_noAlias = false;
    bool m_queryOn = false, m_queryOpen = false; // GPU time per picture
    GLuint m_query[4]{};
    u32 m_queryAt = 0;
    u64 m_queryCount = 0;
    double m_gpuTime = 0.0;
    void queryEnd()
    {
        if (!m_queryOpen)
            return;
        glEndQuery(GL_TIME_ELAPSED_EXT);
        m_queryOpen = false;
        m_queryAt = (m_queryAt + 1u) & 3u;
        if (++m_queryCount >= 4u) // the oldest of four is about to be used again
        {
            GLuint ns = 0;
            glGetQueryObjectuiv(m_query[m_queryAt], GL_QUERY_RESULT, &ns);
            m_gpuTime += ns * 1.0e-9;
        }
    }
    int m_lastPicture = 0;
    u64 m_statReadback = 0, m_statLoad = 0, m_statAtlas = 0, m_statCopy = 0, m_statWait = 0;
    std::vector<u32> m_pixels;

    static GLuint gpuShader(GLenum kind, const char *body)
    {
        const GLuint s = glCreateShader(kind);
        const std::string t = "#define T " + (readTraceEnv("PS2X_GS_T").empty() ? std::string("0") : readTraceEnv("PS2X_GS_T")) + "\n";
        const char *src[3] = {gsgpu::kHead, t.c_str(), body};
        glShaderSource(s, 3, src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[2048]{};
            glGetShaderInfoLog(s, sizeof(log) - 1, nullptr, log);
            std::cerr << "[gpu] shader: " << log << std::endl;
        }
        return s;
    }
    static GLuint gpuLink(const char *vs, const char *fs)
    {
        const GLuint p = glCreateProgram();
        glAttachShader(p, gpuShader(GL_VERTEX_SHADER, vs));
        glAttachShader(p, gpuShader(GL_FRAGMENT_SHADER, fs));
        glLinkProgram(p);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[2048]{};
            glGetProgramInfoLog(p, sizeof(log) - 1, nullptr, log);
            std::cerr << "[gpu] link: " << log << std::endl;
            return 0;
        }
        return p;
    }
    static GLuint gpuTex2D(GLenum format, int w, int h)
    {
        GLuint t = 0;
        glGenTextures(1, &t);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return t;
    }

    bool gpuFail(const char *why)
    {
        std::cerr << "[gpu] " << why << ": software drawing" << std::endl;
        if (m_eglContext != EGL_NO_CONTEXT)
        {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(m_eglDisplay, m_eglContext);
            m_eglContext = EGL_NO_CONTEXT;
        }
        return false;
    }
    bool gpuInit()
    {
        if (readTraceEnv("PS2X_GS_GPU") == "0")
            return gpuFail("switched off");
        const std::string scale = readTraceEnv("PS2X_GS_SCALE");
        m_scale = scale.empty() ? 1 : std::clamp(std::atoi(scale.c_str()), 1, 4);
        m_eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        EGLConfig config{};
        EGLint n = 0;
        const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
        const EGLint attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
        if (!eglInitialize(m_eglDisplay, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API) || !eglChooseConfig(m_eglDisplay, want, &config, 1, &n) || n < 1 ||
            (m_eglContext = eglCreateContext(m_eglDisplay, config, EGL_NO_CONTEXT, attr)) == EGL_NO_CONTEXT ||
            !eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, m_eglContext))
            return gpuFail("no OpenGL ES 3.2 context");
        const std::string ext = std::string(reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS))) + " ";
        GLint block = 0;
        glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &block);
        auto storage = reinterpret_cast<PFNGLBUFFERSTORAGEEXTPROC>(eglGetProcAddress("glBufferStorageEXT"));
        if (ext.find("GL_EXT_shader_framebuffer_fetch ") == std::string::npos || ext.find("GL_EXT_buffer_storage ") == std::string::npos || !storage || block < 65536)
            return gpuFail("missing GPU features");
        m_program = gpuLink(gsgpu::kVertex, gsgpu::kFragment);
        m_presentProgram = gpuLink(gsgpu::kPresentVertex, gsgpu::kPresentFragment);
        if (!m_program || !m_presentProgram)
            return gpuFail("shader error");
        glUseProgram(m_program);
        m_uView = glGetUniformLocation(m_program, "uView");
        m_uTargetSize = glGetUniformLocation(m_program, "uTargetSize");
        glUniform1i(glGetUniformLocation(m_program, "uAtlas"), 0);
        glUniform1i(glGetUniformLocation(m_program, "uTarget"), 1);
        glUniformBlockBinding(m_program, glGetUniformBlockIndex(m_program, "States"), 0);
        glUseProgram(m_presentProgram);
        glUniform1i(glGetUniformLocation(m_presentProgram, "uOne"), 1);
        glUniform1i(glGetUniformLocation(m_presentProgram, "uTwo"), 2);
        m_pA = glGetUniformLocation(m_presentProgram, "uA");
        m_pB = glGetUniformLocation(m_presentProgram, "uB");
        m_pSize = glGetUniformLocation(m_presentProgram, "uSize");
        m_pMode = glGetUniformLocation(m_presentProgram, "uMode");
        glGenTextures(1, &m_atlas);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D_ARRAY, m_atlas);
        glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, kAtlas, kAtlas, kLayers);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenVertexArrays(1, &m_emptyVao);
        glGenVertexArrays(1, &m_vao);
        glBindVertexArray(m_vao);
        glGenBuffers(3, m_buffers);
        const GLenum kinds[3] = {GL_ARRAY_BUFFER, GL_ELEMENT_ARRAY_BUFFER, GL_UNIFORM_BUFFER};
        const size_t sizes[3] = {kVertBytes * kSegments, kIndexBytes * kSegments, kStateBytes * kSegments};
        for (int i = 0; i < 3; ++i)
        {
            const GLbitfield bits = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT;
            glBindBuffer(kinds[i], m_buffers[i]);
            storage(kinds[i], static_cast<GLsizeiptr>(sizes[i]), nullptr, bits);
            m_mapped[i] = static_cast<u8 *>(glMapBufferRange(kinds[i], 0, static_cast<GLsizeiptr>(sizes[i]), bits));
            if (!m_mapped[i])
                return gpuFail("no buffers");
        }
        for (GLuint i = 0; i < 4; ++i)
            glEnableVertexAttribArray(i);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 32, nullptr);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<void *>(12));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_FALSE, 32, reinterpret_cast<void *>(24));
        glVertexAttribIPointer(3, 2, GL_UNSIGNED_SHORT, 32, reinterpret_cast<void *>(28));
        glGenFramebuffers(1, &m_tempFbo);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DITHER);
        glDisable(GL_CULL_FACE);
        glEnable(GL_SCISSOR_TEST);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        m_queryOn = ext.find("GL_EXT_disjoint_timer_query ") != std::string::npos;
        if (m_queryOn)
            glGenQueries(4, m_query);
        auto &pics = gsgpu::pictures();
        pics.display = m_eglDisplay;
        pics.createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        pics.destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        pics.createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
        pics.destroySync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
        pics.waitSync = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(eglGetProcAddress("eglWaitSyncKHR"));
        if (!pics.createImage || !pics.destroyImage || !pics.createSync || !pics.destroySync || !pics.waitSync)
            return gpuFail("no shared pictures");
        pics.active = true;
        std::cerr << "[gpu] " << glGetString(GL_RENDERER) << ", scale " << m_scale << ", error " << glGetError() << std::endl;
        return true;
    }

    // ---- targets and GS memory -----------------------------------------------------------------------------------
    static void minus(PageSet &a, const PageSet &b)
    {
        for (int i = 0; i < 8; ++i)
            a.w[i] &= ~b.w[i];
    }
    static void plus(PageSet &a, const PageSet &b)
    {
        for (int i = 0; i < 8; ++i)
            a.w[i] |= b.w[i];
    }
    PageSet ownedBy(const Target *t, const PageSet &in) const // null: by any target
    {
        PageSet r;
        in.each([&](u32 p) { if (t ? m_owner[p] == t : m_owner[p] != nullptr) r.set(p); });
        return r;
    }
    static bool any(const PageSet &a) { return a.hits(a); }
    // x, y of a page inside a target, or false when it is outside
    static bool pageAt(const Target &t, u32 page, int &x, int &y, int &h)
    {
        const u32 i = (page - t.bp) & 511u;
        h = static_cast<int>(gsfast::layouts().l[t.psm].ph);
        x = static_cast<int>(i % t.bw) * 64;
        y = static_cast<int>(i / t.bw) * h;
        return y < t.h;
    }
    static u32 family(u32 psm) { return psm == GS_PSM_CT24 ? u32(GS_PSM_CT32) : psm == GS_PSM_Z24 ? u32(GS_PSM_Z32) : psm; }

    GLuint gpuCreate(const Target &t) { return gpuTex2D(t.depth ? GL_R32UI : GL_RGBA8, t.w * m_scale, t.h * m_scale); }
    void dropFbos()
    {
        for (auto &f : m_fbos)
            glDeleteFramebuffers(1, &f.second);
        m_fbos.clear();
    }
    Target *target(bool depth, u32 bp, u32 bw, u32 psm, int h)
    {
        psm = family(psm);
        h = (h + 31) & ~31;
        for (auto &t : m_targets)
            if (t->depth == depth && t->bp == bp && t->bw == bw && t->psm == psm)
            {
                t->lastUse = ++m_gpuClock;
                if (t->h < h)
                {
                    gpuFlush();
                    const GLuint old = t->tex;
                    const int oldH = t->h;
                    t->h = h;
                    t->tex = gpuCreate(*t);
                    glCopyImageSubData(old, GL_TEXTURE_2D, 0, 0, 0, 0, t->tex, GL_TEXTURE_2D, 0, 0, 0, 0, t->w * m_scale, oldH * m_scale, 1);
                    glDeleteTextures(1, &old);
                    dropFbos();
                }
                return t.get();
            }
        if (m_targets.size() >= 24u)
        {
            gpuFlush();
            auto e = std::min_element(m_targets.begin(), m_targets.end(), [](auto &a, auto &b) { return a->lastUse < b->lastUse; });
            PageSet all;
            for (u32 p = 0; p < 512u; ++p)
                all.set(p);
            readback(**e, ownedBy(e->get(), all));
            glDeleteTextures(1, &(*e)->tex);
            dropFbos();
            m_targets.erase(e);
        }
        auto t = std::make_unique<Target>();
        t->depth = depth;
        t->bp = bp;
        t->bw = bw;
        t->psm = psm;
        t->w = static_cast<int>(bw) * 64;
        t->h = h;
        t->tex = gpuCreate(*t);
        t->lastUse = ++m_gpuClock;
        std::cerr << "[gpu] target " << (depth ? "depth " : "frame ") << std::hex << bp << " psm " << psm << std::dec << " " << t->w << "x" << h << std::endl;
        m_targets.push_back(std::move(t));
        return m_targets.back().get();
    }

    // GPU -> GS memory, for pages this target owns
    void readback(Target &t, const PageSet &pages)
    {
        int x0 = 1 << 20, y0 = 1 << 20, x1 = 0, y1 = 0, x, y, ph;
        pages.each([&](u32 p)
        {
            if (!pageAt(t, p, x, y, ph))
                return;
            x0 = std::min(x0, x);
            y0 = std::min(y0, y);
            x1 = std::max(x1, x + 64);
            y1 = std::max(y1, y + ph);
        });
        if (x0 >= x1)
            return;
        ++m_statReadback;
        static const bool trace = readTraceEnv("PS2X_GS_TRACE") == "1";
        if (trace)
        {
            int n = 0;
            pages.each([&](u32) { ++n; });
            std::cerr << "[gpu] readback " << (t.depth ? "depth " : "frame ") << std::hex << t.bp << std::dec << " bw " << t.bw << " pages " << n << std::endl;
        }
        y1 = std::min(y1, t.h);
        const int w = x1 - x0, h = y1 - y0, S = m_scale;
        const size_t words = t.depth ? 4u : 1u, stride = static_cast<size_t>(w) * S * words, step = static_cast<size_t>(S) * words;
        m_pixels.resize(stride * h * S);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, m_tempFbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
        glReadPixels(x0 * S, y0 * S, w * S, h * S, t.depth ? GL_RGBA_INTEGER : GL_RGBA, t.depth ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, m_pixels.data());
        const gsfast::Layout &l = gsfast::layouts().l[t.psm];
        u32 *v32 = reinterpret_cast<u32 *>(m_inner.m_vram);
        u16 *v16 = reinterpret_cast<u16 *>(m_inner.m_vram);
        pages.each([&](u32 p)
        {
            m_owner[p] = nullptr;
            m_hashValid[p] = false;
            ++m_vramVersion;
            if (!pageAt(t, p, x, y, ph))
                return;
            for (int j = 0; j < ph && y + j < y1; ++j)
            {
                const u16 *row = l.row(static_cast<u32>(j));
                const u32 *src = m_pixels.data() + static_cast<size_t>(y + j - y0) * S * stride + static_cast<size_t>(x - x0) * step;
                if (l.bits == 32u)
                    for (u32 i = 0; i < 64u; ++i)
                        v32[p * 2048u + row[i]] = src[i * step];
                else
                    for (u32 i = 0; i < 64u; ++i)
                    {
                        const u32 c = src[i * step];
                        v16[p * 4096u + row[i]] = static_cast<u16>(t.depth ? c : ((c >> 3) & 0x1Fu) | ((c >> 6) & 0x3E0u) | ((c >> 9) & 0x7C00u) | ((c >> 16) & 0x8000u));
                    }
            }
        });
    }
    // Makes GS memory right for these pages (before the CPU reads them).
    void toMemory(const PageSet &pages)
    {
        if (!m_gpu)
            return;
        if (pages.hits(m_written))
            gpuFlush();
        for (auto &t : m_targets)
        {
            const PageSet mine = ownedBy(t.get(), pages);
            if (any(mine))
                readback(*t, mine);
        }
    }
    // The CPU is about to change these pages.
    void cpuWrites(const PageSet &pages)
    {
        if (!m_gpu)
            return;
        toMemory(pages);
        for (auto &t : m_targets)
            minus(t->valid, pages);
    }
    void allToMemory()
    {
        PageSet all;
        for (u64 &w : all.w)
            w = ~0ull;
        toMemory(all);
    }
    // GS memory (or another target) -> this target
    void load(Target &t, const PageSet &pages)
    {
        PageSet need = pages;
        minus(need, t.valid);
        if (!any(need))
            return;
        for (auto &o : m_targets)
            if (o.get() != &t)
            {
                const PageSet mine = ownedBy(o.get(), need);
                if (!any(mine))
                    continue;
                if (mine.hits(m_written))
                    gpuFlush();
                readback(*o, mine);
            }
        const gsfast::Layout &l = gsfast::layouts().l[t.psm];
        const u32 *v32 = reinterpret_cast<const u32 *>(m_inner.m_vram);
        const u16 *v16 = reinterpret_cast<const u16 *>(m_inner.m_vram);
        const int S = m_scale;
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, t.tex);
        need.each([&](u32 p)
        {
            int x, y, ph;
            if (!pageAt(t, p, x, y, ph))
                return;
            ++m_statLoad;
            const int h = std::min(ph, t.h - y);
            m_pixels.resize(static_cast<size_t>(64 * S) * (h * S));
            for (int j = 0; j < h * S; ++j)
            {
                const u16 *row = l.row(static_cast<u32>(j / S));
                u32 *dst = m_pixels.data() + static_cast<size_t>(j) * 64u * S;
                for (int i = 0; i < 64 * S; ++i)
                {
                    const u32 at = row[i / S];
                    if (l.bits == 32u)
                        dst[i] = v32[p * 2048u + at];
                    else
                    {
                        const u32 c = v16[p * 4096u + at];
                        dst[i] = t.depth ? c : ((c & 31u) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | ((c & 0x8000u) << 16);
                    }
                }
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, x * S, y * S, 64 * S, h * S, t.depth ? GL_RED_INTEGER : GL_RGBA, t.depth ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, m_pixels.data());
            t.valid.set(p);
        });
    }
    void gpuWrote(Target &t, const PageSet &pages)
    {
        for (auto &o : m_targets)
            if (o.get() != &t)
                minus(o->valid, pages);
        plus(t.valid, pages);
        plus(m_written, pages);
        pages.each([&](u32 p)
        {
            m_owner[p] = &t;
            m_hashValid[p] = false;
            ++m_vramVersion;
        });
    }

    // ---- textures ------------------------------------------------------------------------------------------------
    Slot atlasSlot(gsfast::Texture &tex, u32 w, u32 h)
    {
        if (tex.gen && m_layers[tex.layer].gen == tex.gen)
        {
            m_layers[tex.layer].lastUse = m_gpuClock;
            return {tex.layer, tex.gen, tex.x, tex.y};
        }
        Slot s;
        u32 hh = 8u;
        while (hh < h)
            hh <<= 1;
        const u32 ww = (w + 7u) & ~7u;
        auto place = [&](u32 n) -> bool
        {
            Layer &l = m_layers[n];
            for (Shelf &f : l.shelves)
                if (f.h == hh && f.x + ww <= kAtlas)
                {
                    s = {n, l.gen, f.x, f.y};
                    f.x += ww;
                    return true;
                }
            if (l.top + hh > kAtlas)
                return false;
            l.shelves.push_back({l.top, hh, ww});
            s = {n, l.gen, 0u, l.top};
            l.top += hh;
            return true;
        };
        u32 at = 0;
        while (at < kLayers && !place(at))
            ++at;
        if (at == kLayers)
        {
            at = 0;
            for (u32 i = 1; i < kLayers; ++i)
                if (m_layers[i].lastUse < m_layers[at].lastUse)
                    at = i;
            gpuFlush(); // it may still be in use by what was gathered
            Layer &l = m_layers[at];
            l.shelves.clear();
            l.top = 0;
            ++l.gen;
            place(at);
        }
        m_layers[at].lastUse = m_gpuClock;
        ++m_statAtlas;
        glActiveTexture(GL_TEXTURE0);
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, static_cast<GLint>(s.x), static_cast<GLint>(s.y), static_cast<GLint>(at), static_cast<GLsizei>(w), static_cast<GLsizei>(h), 1, GL_RGBA, GL_UNSIGNED_BYTE, tex.texels.data());
        tex.layer = s.layer;
        tex.gen = s.gen;
        tex.x = s.x;
        tex.y = s.y;
        return s;
    }

    // ---- drawing -------------------------------------------------------------------------------------------------
    void endBatch()
    {
        m_nVerts = m_nIndices = m_nStates = 0;
        m_lastState = UINT32_MAX;
        m_prevState = UINT32_MAX;
        m_written = PageSet{};
        m_rx0 = m_ry0 = 4096;
        m_rx1 = m_ry1 = -1;
        m_zWritten = false;
        ++m_gpuClock;
    }
    void gpuFlush()
    {
        if (!m_nIndices)
            return endBatch();
        ++m_statGroups;
        if (m_queryOn && !m_queryOpen)
        {
            m_queryOpen = true;
            glBeginQuery(GL_TIME_ELAPSED_EXT, m_query[m_queryAt]);
        }
        GLuint &fbo = m_fbos[(static_cast<u64>(m_bColor->tex) << 32) | m_bDepth->tex];
        if (!fbo)
        {
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_bColor->tex, 0);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, m_bDepth->tex, 0);
            const GLenum both[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
            glDrawBuffers(2, both);
            const GLenum st = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
            if (st != GL_FRAMEBUFFER_COMPLETE)
                std::cerr << "[gpu] framebuffer " << std::hex << st << std::dec << std::endl;
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        const int S = m_scale;
        glViewport(0, 0, m_bColor->w * S, m_bColor->h * S);
        glScissor(m_bScissor.x0 * S, m_bScissor.y0 * S, (m_bScissor.x1 + 1 - m_bScissor.x0) * S, (m_bScissor.y1 + 1 - m_bScissor.y0) * S);
        glUseProgram(m_program);
        glBindVertexArray(m_vao);
        glUniform4f(m_uView, 2.0f / static_cast<float>(m_bColor->w), 2.0f / static_cast<float>(m_bColor->h), 0.0f, 0.0f);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_bSource);
        glUniform4i(m_uTargetSize, m_bSourceW - 1, m_bSourceH - 1, S, 0);
        const size_t base = m_segment;
        glBindBufferRange(GL_UNIFORM_BUFFER, 0, m_buffers[2], static_cast<GLintptr>(base * kStateBytes + m_offset[2]), 65536);
        glDrawElementsBaseVertex(GL_TRIANGLES, static_cast<GLsizei>(m_nIndices), GL_UNSIGNED_SHORT, reinterpret_cast<void *>(base * kIndexBytes + m_offset[1]),
                                 static_cast<GLint>((base * kVertBytes + m_offset[0]) / sizeof(Vertex)));
        m_offset[0] += m_nVerts * sizeof(Vertex);
        m_offset[1] += (m_nIndices * 2u + 63u) & ~size_t(63);
        m_offset[2] += 65536u;
        if (m_offset[0] + kBatchVerts * sizeof(Vertex) + 256u > kVertBytes || m_offset[1] + kBatchIndices * 2u + 256u > kIndexBytes || m_offset[2] + 65536u > kStateBytes)
        {
            m_fences[m_segment] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            m_segment = (m_segment + 1u) % kSegments;
            if (m_fences[m_segment])
            {
                ++m_statWait;
                glClientWaitSync(m_fences[m_segment], GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
                glDeleteSync(m_fences[m_segment]);
                m_fences[m_segment] = nullptr;
            }
            m_offset[0] = m_offset[1] = m_offset[2] = 0;
        }
        endBatch();
    }

    void gpuState(u32 index, const GSDrawState &gs)
    {
        using namespace gsfast;
        const GSContext &c = gs.context;
        State &s = m_gs;
        s = State{};
        m_curSupported = resolveState(gs, s);
        if (!m_curSupported)
        {
            m_lastState = index;
            return;
        }
        const bool noDepth = !(s.ztst >= 2u || s.zwrite);
        const int limit = c.scissor.y1 < 1024 ? c.scissor.y1 + 1 : 32;
        Target *color = target(false, c.frame.fbp & 511u, s.fbw, s.fpsm, limit);
        Target *depth = nullptr;
        if (noDepth && m_bDepth && m_bColor == color)
            depth = m_bDepth;
        else if (s.fbw == 1u && !m_noAlias) // one page wide: the first page is the same in a wider depth buffer
            for (auto &t : m_targets)
                if (t->depth && t->bp == (c.zbuf.zbp & 511u) && t->psm == family(s.zpsm) && t->bw > 1u && t->h >= 64 && (c.scissor.y1 < 64 || c.scissor.y1 >= 1024))
                    depth = t.get();
        if (!depth)
            depth = target(true, c.zbuf.zbp & 511u, s.fbw, noDepth ? u32(GS_PSM_Z16S) : s.zpsm, color->h);
        GLuint source = 0;
        int sw = 1, sh = 1;
        Slot slot;
        u32 texa = 0;
        if (s.textured)
        {
            const u32 w = axisSize(s.wrapU, gs.textureWidth, s.minU, s.maxU), h = axisSize(s.wrapV, gs.textureHeight, s.minV, s.maxV);
            PageSet pages;
            addPages(pages, c.tex0.psm, c.tex0.tbp0, c.tex0.tbw, 0, 0, static_cast<int>(w) - 1, static_cast<int>(h) - 1);
            if (any(ownedBy(nullptr, pages)))
            {
                Target *from = nullptr;
                for (auto &t : m_targets)
                    if (!t->depth && t->bp * 32u == c.tex0.tbp0 && t->bw == c.tex0.tbw && t->psm == family(c.tex0.psm) && layouts().l[t->psm].bits == 32u)
                        from = t.get();
                if (from)
                {
                    PageSet inside;
                    pages.each([&](u32 p) { int x, y, ph; if (pageAt(*from, p, x, y, ph)) inside.set(p); });
                    PageSet miss = inside;
                    minus(miss, from->valid);
                    if (inside.hits(m_written) || (any(miss) && m_bSource == from->tex))
                        gpuFlush();
                    load(*from, inside);
                    from->lastUse = ++m_gpuClock;
                    source = from->tex;
                    sw = from->w;
                    sh = from->h;
                    if (from == color) // draws on what it reads: read a copy
                    {
                        gpuFlush();
                        ++m_statCopy;
                        if (m_copyW != sw || m_copyH != sh)
                        {
                            glDeleteTextures(1, &m_copyTex);
                            m_copyTex = gpuTex2D(GL_RGBA8, sw * m_scale, sh * m_scale);
                            m_copyW = sw;
                            m_copyH = sh;
                        }
                        glCopyImageSubData(source, GL_TEXTURE_2D, 0, 0, 0, 0, m_copyTex, GL_TEXTURE_2D, 0, 0, 0, 0, sw * m_scale, sh * m_scale, 1);
                        source = m_copyTex;
                    }
                    texa = gs.texa.ta0 | (gs.texa.aem ? 256u : 0u) | (c.tex0.psm == GS_PSM_CT24 ? 512u : 0u);
                }
                else
                    toMemory(pages);
            }
            if (!source)
            {
                Timed t{m_time[TTexture]};
                s.tex = texture(gs, w, h, pages);
                slot = atlasSlot(*s.tex, w, h);
            }
        }
        GSScissorReg sc = c.scissor;
        sc.x1 = static_cast<uint16_t>(std::min<int>(sc.x1, color->w - 1));
        sc.y1 = static_cast<uint16_t>(std::min<int>(sc.y1, color->h - 1));
        const bool sameScissor = sc.x0 == m_bScissor.x0 && sc.x1 == m_bScissor.x1 && sc.y0 == m_bScissor.y0 && sc.y1 == m_bScissor.y1;
        if (m_nIndices && (color != m_bColor || depth != m_bDepth || (source && m_bSource && source != m_bSource) || !sameScissor || m_nStates >= kBatchStates || m_nVerts + 64u > kBatchVerts))
            gpuFlush();
        if (!m_nIndices)
        {
            endBatch();
            m_bColor = color;
            m_bDepth = depth;
            m_bScissor = sc;
            m_bSource = 0;
            m_bSourceW = m_bSourceH = 1;
            m_vp = reinterpret_cast<Vertex *>(m_mapped[0] + m_segment * kVertBytes + m_offset[0]);
            m_ip = reinterpret_cast<u16 *>(m_mapped[1] + m_segment * kIndexBytes + m_offset[1]);
            m_sp = reinterpret_cast<u32 *>(m_mapped[2] + m_segment * kStateBytes + m_offset[2]);
        }
        if (source)
        {
            m_bSource = source;
            m_bSourceW = sw;
            m_bSourceH = sh;
        }
        if (slot.gen)
            m_layers[slot.layer].lastUse = m_gpuClock;
        const bool rgb24 = s.fpsm == GS_PSM_CT24 || s.fpsm == GS_PSM_Z24;
        m_covered = !s.blend && !s.fbmsk && s.atst == 1u && !s.date;
        const u32 o[12] = {
            slot.x | (slot.y << 16), slot.layer,
            (static_cast<u32>(s.sizeU - 1) & 65535u) | (static_cast<u32>(s.sizeV - 1) << 16),
            (s.textured ? 1u : 0u) | (s.persp ? 2u : 0u) | (s.linear ? 4u : 0u) | (s.tcc ? 8u : 0u) | (static_cast<u32>(s.tfx & 3u) << 4) | (s.fog ? 64u : 0u) |
                (source ? 128u : 0u) | (s.f16 ? 256u : 0u) | (rgb24 ? 512u : 0u) | (s.date ? 1024u : 0u) | (s.datm ? 2048u : 0u) | (s.blend ? 4096u : 0u) |
                (s.pabe ? 8192u : 0u) | (s.wrapColor ? 16384u : 0u) | (s.zwrite ? 32768u : 0u) | (static_cast<u32>(s.ztst) << 16) | (s.fba ? 1u << 18 : 0u) |
                (s.fwrite ? 1u << 19 : 0u) | (s.fpsm == GS_PSM_CT32 ? 1u << 20 : 0u) | (static_cast<u32>(s.wrapU) << 24) | (static_cast<u32>(s.wrapV) << 26),
            static_cast<u32>(s.minU) | (static_cast<u32>(s.maxU) << 16), static_cast<u32>(s.minV) | (static_cast<u32>(s.maxV) << 16),
            gs.fogR | (static_cast<u32>(gs.fogG) << 8) | (static_cast<u32>(gs.fogB) << 16),
            s.ba | (static_cast<u32>(s.bb) << 2) | (static_cast<u32>(s.bc) << 4) | (static_cast<u32>(s.bd) << 6) | (static_cast<u32>(s.fix) << 8),
            s.fbmsk, s.zmax, s.atst | (static_cast<u32>(s.aref) << 3) | (static_cast<u32>(s.afail) << 11), texa};
        m_stateId = m_nStates++;
        std::memcpy(m_sp + m_stateId * 16u, o, sizeof(o));
        m_prevState = UINT32_MAX;
        m_lastState = index;
    }

    void gpuSlow(const GSDrawState &gs, const GSVertex *v, int count)
    {
        using namespace gsfast;
        const GSContext &c = gs.context;
        ++m_statSlow;
        gpuFlush();
        allToMemory();
        GSPrimitiveBatch b{};
        b.vertexCount = static_cast<u8>(count);
        for (int i = 0; i < count; ++i)
            b.vertices[static_cast<size_t>(i)] = v[i];
        b.state = gs;
        m_inner.m_texturePageCache.Invalidate();
        m_inner.DrawPrimitive(b);
        PageSet set;
        const u32 bw = std::max<u32>(c.frame.fbw, 1u);
        addPages(set, c.frame.psm, c.frame.fbp << 5, bw, c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1);
        addPages(set, c.zbuf.psm, c.zbuf.zbp << 5, bw, c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1);
        for (auto &t : m_targets)
            minus(t->valid, set);
        dirtyTarget(c);
    }

    void gpuDraw(u32 index, const GSDrawState &gs, const GSVertex *v, int count)
    {
        ++m_statPrims;
        for (int tries = 0; tries < 4; ++tries)
        {
            if (m_nVerts + 8u > kBatchVerts || m_nIndices + 8u > kBatchIndices)
                gpuFlush();
            if (m_lastState != index)
            {
                Timed t{m_time[TState]};
                gpuState(index, gs);
            }
            if (!m_curSupported)
                break;
            if (gpuPrim(gs, v))
                return;
        }
        gpuSlow(gs, v, count);
    }

    // False: the batch had to be closed first, try again.
    bool gpuPrim(const GSDrawState &gs, const GSVertex *v)
    {
        using namespace gsfast;
        const GSContext &c = gs.context;
        const State &s = m_gs;
        if (s.ztst == 0u)
            return true;
        if (gs.prim.type == GS_PRIM_SPRITE)
        {
            Prim p;
            if (!setupSprite(p, s, v))
                return true;
            if (!touch(gs, p.x0, p.y0, p.x1, p.y1, true))
                return false;
            const float e = 0.5f / static_cast<float>(m_scale);
            const float xs[2] = {static_cast<float>(p.x0), static_cast<float>(p.x1 + 1)}, ys[2] = {static_cast<float>(p.y0), static_cast<float>(p.y1 + 1)};
            for (u32 i = 0; i < 4u; ++i)
            {
                const float x = xs[i & 1u], y = ys[i >> 1];
                const Vertex o{x, y, static_cast<float>(v[1].z), s.textured ? p.u.b + p.u.dx * (x - e) : 0.0f, s.textured ? p.v.b + p.v.dy * (y - e) : 0.0f, 1.0f,
                               {v[1].r, v[1].g, v[1].b, v[1].a}, static_cast<u16>(m_stateId), v[1].fog};
                m_vp[m_nVerts + i] = o;
            }
            const u16 b = static_cast<u16>(m_nVerts);
            const u16 idx[6] = {b, static_cast<u16>(b + 1), static_cast<u16>(b + 2), static_cast<u16>(b + 1), static_cast<u16>(b + 3), static_cast<u16>(b + 2)};
            std::memcpy(m_ip + m_nIndices, idx, sizeof(idx));
            m_nVerts += 4u;
            m_nIndices += 6u;
            m_prevState = UINT32_MAX;
            return true;
        }

        const float ox = static_cast<float>(c.xyoffset.ofx) * 0.0625f, oy = static_cast<float>(c.xyoffset.ofy) * 0.0625f;
        const float x0 = v[0].x - ox, y0 = v[0].y - oy, x1 = v[1].x - ox, y1 = v[1].y - oy, x2 = v[2].x - ox, y2 = v[2].y - oy;
        const int bx0 = std::max<int>(static_cast<int>(std::ceil(std::min(std::min(x0, x1), x2))), c.scissor.x0), bx1 = std::min<int>(static_cast<int>(std::floor(std::max(std::max(x0, x1), x2))), c.scissor.x1);
        const int by0 = std::max<int>(static_cast<int>(std::ceil(std::min(std::min(y0, y1), y2))), c.scissor.y0), by1 = std::min<int>(static_cast<int>(std::floor(std::max(std::max(y0, y1), y2))), c.scissor.y1);
        if (bx0 > bx1 || by0 > by1 || (x1 - x0) * (y2 - y0) == (y1 - y0) * (x2 - x0))
        {
            m_prevState = UINT32_MAX;
            return true;
        }
        if ((bx0 < m_rx0 || by0 < m_ry0 || bx1 > m_rx1 || by1 > m_ry1 || (s.zwrite && !m_zWritten)) && !touch(gs, bx0, by0, bx1, by1, false))
            return false;
        const float shift = (0.5f - 1.0f / 128.0f) / static_cast<float>(m_scale);
        u16 idx[3];
        auto make = [&](int i, float x, float y)
        {
            const GSVertex &a = v[i];
            const GSVertex &f = s.gouraud ? a : v[2];
            Vertex o;
            o.x = x + shift;
            o.y = y + shift;
            o.z = static_cast<float>(a.z);
            if (!s.textured)
                o.s = o.t = o.q = 0.0f;
            else if (s.persp)
            {
                o.s = a.s * static_cast<float>(gs.textureWidth);
                o.t = a.t * static_cast<float>(gs.textureHeight);
                o.q = a.q;
            }
            else
            {
                o.s = static_cast<float>(a.u) * 0.0625f;
                o.t = static_cast<float>(a.v) * 0.0625f;
                o.q = 1.0f;
            }
            o.c[0] = f.r;
            o.c[1] = f.g;
            o.c[2] = f.b;
            o.c[3] = f.a;
            o.state = static_cast<u16>(m_stateId);
            o.fog = a.fog;
            m_vp[m_nVerts] = o;
            idx[i] = static_cast<u16>(m_nVerts++);
        };
        // A strip shares two vertices with the triangle before it.
        if (s.gouraud && m_prevState == m_stateId && (v == m_prevV + 1 || (v == m_prevV + 3 && std::memcmp(v, v - 2, sizeof(GSVertex) * 2u) == 0)))
        {
            idx[0] = m_prev[1];
            idx[1] = m_prev[2];
        }
        else
        {
            make(0, x0, y0);
            make(1, x1, y1);
        }
        make(2, x2, y2);
        std::memcpy(m_ip + m_nIndices, idx, sizeof(idx));
        std::memcpy(m_prev, idx, sizeof(idx));
        m_nIndices += 3u;
        m_prevState = m_stateId;
        m_prevV = v;
        return true;
    }

    // This area is about to be drawn: its pages must be in the targets. False when that closed the batch.
    bool touch(const GSDrawState &gs, int x0, int y0, int x1, int y1, bool sprite)
    {
        using namespace gsfast;
        const State &s = m_gs;
        (void)gs;
        const bool zused = s.ztst >= 2u || s.zwrite;
        if (m_bDepth->bw != m_bColor->bw && y1 >= 64)
        {
            gpuFlush();
            m_noAlias = true;
            return false;
        }
        if (y1 >= m_bColor->h || (zused && y1 >= m_bDepth->h))
        {
            Target *color = m_bColor, *depth = m_bDepth;
            gpuFlush();
            target(false, color->bp, color->bw, color->psm, y1 + 1);
            target(true, depth->bp, depth->bw, depth->psm, y1 + 1);
            m_lastState = UINT32_MAX;
            return false;
        }
        const int ax0 = std::min(m_rx0, x0), ay0 = std::min(m_ry0, y0), ax1 = std::max(m_rx1, x1), ay1 = std::max(m_ry1, y1);
        auto prepare = [&](Target &t, u32 psm, bool written, bool covered)
        {
            PageSet pages;
            addPages(pages, psm, t.bp << 5, t.bw, ax0, ay0, ax1, ay1);
            PageSet need = pages;
            minus(need, t.valid);
            if (any(need))
            {
                if (covered) // pages this sprite overwrites completely need not be loaded
                    pages.each([&](u32 p)
                    {
                        int x, y, ph;
                        if (pageAt(t, p, x, y, ph) && x >= x0 && x + 63 <= x1 && y >= y0 && std::min(y + ph, t.h) - 1 <= y1)
                            need.w[p >> 6] &= ~(1ull << (p & 63u));
                    });
                if (any(need))
                    load(t, need);
            }
            if (written)
                gpuWrote(t, pages);
        };
        if (s.fwrite || s.needDest)
            prepare(*m_bColor, s.fpsm, s.fwrite, sprite && m_covered);
        if (zused && m_lastState != UINT32_MAX)
            prepare(*m_bDepth, s.zpsm, s.zwrite, sprite && s.ztst == 1u && s.atst == 1u && !s.date);
        if (m_lastState == UINT32_MAX)
            return false;
        m_rx0 = ax0;
        m_ry0 = ay0;
        m_rx1 = ax1;
        m_ry1 = ay1;
        m_zWritten |= s.zwrite;
        return true;
    }

    // ---- the picture ---------------------------------------------------------------------------------------------
    // A picture nobody is looking at, of this size.
    gsgpu::Pictures::Slot &freePicture(int w, int h, int realW, int realH, int &index)
    {
        auto &pics = gsgpu::pictures();
        {
            std::lock_guard<std::mutex> l(pics.m);
            // in turn: the GPU may still be showing the one before
            do
                m_lastPicture = (m_lastPicture + 1) % 6;
            while (m_lastPicture == pics.ready || m_lastPicture == pics.shown || m_lastPicture == pics.before);
            index = m_lastPicture;
        }
        auto &s = pics.slot[index];
        if (s.w != w || s.h != h)
        {
            if (s.image != EGL_NO_IMAGE_KHR)
                pics.destroyImage(pics.display, s.image);
            glDeleteFramebuffers(1, &s.fbo);
            glDeleteTextures(1, &s.tex);
            s.tex = gpuTex2D(GL_RGBA8, w, h);
            glGenFramebuffers(1, &s.fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.tex, 0);
            const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
            s.image = pics.createImage(pics.display, m_eglContext, EGL_GL_TEXTURE_2D_KHR, reinterpret_cast<EGLClientBuffer>(static_cast<uintptr_t>(s.tex)), attr);
            if (s.image == EGL_NO_IMAGE_KHR)
                std::cerr << "[gpu] no image: " << std::hex << eglGetError() << std::dec << std::endl;
            s.w = w;
            s.h = h;
            ++s.made;
        }
        s.realW = realW;
        s.realH = realH;
        return s;
    }
    void showPicture(int index)
    {
        auto &pics = gsgpu::pictures();
        auto &s = pics.slot[index];
        const EGLSyncKHR sync = pics.createSync(pics.display, EGL_SYNC_FENCE_KHR, nullptr);
        glFlush();
        std::lock_guard<std::mutex> l(pics.m);
        if (s.sync != EGL_NO_SYNC_KHR)
            pics.destroySync(pics.display, s.sync);
        s.sync = sync;
        s.changed = m_statPrims + m_statUpload != m_drawnAtPicture;
        m_drawnAtPicture = m_statPrims + m_statUpload;
        pics.ready = index;
        ++pics.serial;
    }
    // A picture made by the CPU (films, odd modes).
    void showPixels(const PresentationFrame &f)
    {
        if (!f)
            return;
        int index = 0;
        auto &s = freePicture(static_cast<int>(f.width), static_cast<int>(f.height), static_cast<int>(f.width), static_cast<int>(f.height), index);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, s.tex);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, kHostFrameWidth);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, s.w, s.h, GL_RGBA, GL_UNSIGNED_BYTE, f.pixels.data());
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        showPicture(index);
    }

    // show: to the window; otherwise the pixels are copied to "out".
    bool gpuPresent(const GSPresentationRequest &r, PresentationFrame &out, bool show)
    {
        const GSPmodeState pmode = decodePmode(r.pmode);
        const GSSmode2State smode2 = decodeSMode2(r.smode2);
        if (smode2.interlaced && !smode2.frameMode)
            return false;
        const u64 fb[2] = {r.dispfb1, r.dispfb2}, disp[2] = {r.display1, r.display2};
        const bool on[2] = {pmode.enableCrt1, pmode.enableCrt2};
        Target *t[2]{};
        GSDisplayReadOrigin origin[2]{};
        u32 w[2]{}, h[2]{};
        bool valid[2]{}, rgb24[2]{};
        for (int i = 0; i < 2; ++i)
        {
            const GSFrameReg f = decodeDisplayFrame(fb[i]);
            valid[i] = on[i] && hasDisplaySetup(disp[i], f);
            if (!valid[i])
                continue;
            decodeDisplaySize(disp[i], w[i], h[i]);
            origin[i] = decodeDisplayReadOrigin(fb[i]);
            rgb24[i] = f.psm == GS_PSM_CT24;
            for (auto &x : m_targets)
                if (!x->depth && x->bp == f.fbp && x->bw == std::max<u32>(f.fbw, 1u) && x->psm == family(f.psm))
                    t[i] = x.get();
            if (!t[i] || static_cast<int>(origin[i].x + w[i]) > t[i]->w || static_cast<int>(h[i]) > t[i]->h || gsfast::layouts().l[t[i]->psm].bits != 32u)
                return false;
        }
        if (!valid[0] && !valid[1])
            return false;
        const int one = valid[0] && valid[1] ? -1 : valid[0] ? 0 : 1;
        if (one >= 0 && r.hasPreferredSource && r.preferredDestFbp == t[one]->bp)
            return false;
        for (int i = 0; i < 2; ++i)
            if (valid[i])
            {
                PageSet pages;
                gsfast::addPages(pages, t[i]->psm, t[i]->bp << 5, t[i]->bw, static_cast<int>(origin[i].x), static_cast<int>(origin[i].y), static_cast<int>(origin[i].x + w[i]) - 1,
                                 std::min<int>(static_cast<int>(origin[i].y + h[i]), t[i]->h) - 1);
                load(*t[i], pages);
            }
        const int S = m_scale;
        const int W = static_cast<int>(one < 0 ? std::max(w[0], w[1]) : w[one]), H = static_cast<int>(one < 0 ? std::max(h[0], h[1]) : h[one]);
        int index = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, freePicture(W * S, H * S, W, H, index).fbo);
        glViewport(0, 0, W * S, H * S);
        glScissor(0, 0, W * S, H * S);
        glUseProgram(m_presentProgram);
        glBindVertexArray(m_emptyVao);
        const int a = one < 0 ? 0 : one, b = one < 0 ? 1 : one;
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, t[a]->tex);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, t[b]->tex);
        glUniform4i(m_pA, static_cast<int>(origin[a].x), static_cast<int>(origin[a].y), S, rgb24[a]);
        glUniform4i(m_pB, static_cast<int>(origin[b].x), static_cast<int>(origin[b].y), S, rgb24[b]);
        glUniform4i(m_pSize, static_cast<int>(w[a]) * S, static_cast<int>(h[a]) * S, static_cast<int>(w[b]) * S, static_cast<int>(h[b]) * S);
        glUniform4i(m_pMode, pmode.mmod ? pmode.alp : -1, static_cast<int>(r.bgcolor & 0xFFFFFFu), one >= 0, pmode.slbg);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        out.width = static_cast<u32>(W);
        out.height = static_cast<u32>(H);
        out.displayFbp = t[a]->bp;
        out.sourceFbp = t[a]->bp;
        queryEnd();
        if (show)
        {
            showPicture(index);
            return true;
        }
        out.pixels.resize(kHostFrameWidth * kHostFrameHeight * 4u);
        Timed timed{m_time[TWait]};
        if (S == 1)
        {
            glPixelStorei(GL_PACK_ROW_LENGTH, kHostFrameWidth);
            glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out.pixels.data());
            glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        }
        else
        {
            m_pixels.resize(static_cast<size_t>(W * S) * (H * S));
            glReadPixels(0, 0, W * S, H * S, GL_RGBA, GL_UNSIGNED_BYTE, m_pixels.data());
            u32 *d = reinterpret_cast<u32 *>(out.pixels.data());
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    d[y * static_cast<int>(kHostFrameWidth) + x] = m_pixels[static_cast<size_t>(y * S) * (W * S) + x * S];
        }
        return true;
    }
#else
    static constexpr bool m_gpu = false;
    void gpuFlush() {}
    void gpuDraw(u32, const GSDrawState &, const GSVertex *, int) {}
    void toMemory(const PageSet &) {}
    void cpuWrites(const PageSet &) {}
    void allToMemory() {}
    bool gpuPresent(const GSPresentationRequest &, PresentationFrame &, bool) { return false; }
    void showPixels(const PresentationFrame &) {}
#endif
