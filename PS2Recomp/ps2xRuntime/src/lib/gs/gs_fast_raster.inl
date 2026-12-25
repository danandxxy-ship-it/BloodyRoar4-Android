// Pixel side of the multi-threaded software GS (see gs_fast_backend.inl, which includes this).
// Coverage follows the GS: a pixel is sampled at its integer coordinate, top-left rule.
namespace gsfast
{
    using u8 = uint8_t;
    using u16 = uint16_t;
    using u32 = uint32_t;
    using u64 = uint64_t;
    using i32 = int32_t;
    using i64 = int64_t;

    struct PageSet
    {
        u64 w[8]{};
        void set(u32 p) { w[p >> 6] |= 1ull << (p & 63u); }
        bool hits(const PageSet &o) const
        {
            u64 r = 0;
            for (int i = 0; i < 8; ++i)
                r |= w[i] & o.w[i];
            return r != 0;
        }
        template <class F>
        void each(F f) const
        {
            for (u32 i = 0; i < 8; ++i)
                for (u64 b = w[i]; b; b &= b - 1)
                    f(i * 64u + static_cast<u32>(__builtin_ctzll(b)));
        }
    };

    // Swizzle of one page: address of (x, y), in pixels of that format, from the page start.
    struct Layout
    {
        u32 pw = 0, ph = 0, bits = 0, pixels = 0;
        std::vector<u16> tab; // ph * pw
        const u16 *row(u32 y) const { return tab.data() + (y & (ph - 1u)) * pw; }
        u32 pageRow(u32 bw, u32 y) const { return (y / ph) * ((bw * 64u) / pw); }
    };

    struct Layouts
    {
        Layout l[64];
        Layouts()
        {
            using namespace GSMem;
            std::vector<u8> mem(MEMORY_SIZE, 0u);
            auto build = [&](u32 psm, u32 pw, u32 ph, u32 bits, auto readFn)
            {
                Layout &o = l[psm];
                o.pw = pw;
                o.ph = ph;
                o.bits = bits;
                o.pixels = 65536u / bits;
                o.tab.assign(static_cast<size_t>(pw) * ph, 0u);
                // The memory is filled with pieces of each unit's own index, so a read returns its address.
                const u32 step = std::min(bits, 16u);
                for (u32 shift = 0; shift < 16u; shift += step)
                {
                    for (u32 i = 0; i < o.pixels; ++i)
                    {
                        const u32 v = i >> shift;
                        if (bits == 32u)
                            reinterpret_cast<u32 *>(mem.data())[i] = v;
                        else if (bits == 16u)
                            reinterpret_cast<u16 *>(mem.data())[i] = static_cast<u16>(v);
                        else if (bits == 8u)
                            mem[i] = static_cast<u8>(v);
                        else
                            mem[i >> 1] = static_cast<u8>((i & 1u) ? ((mem[i >> 1] & 0x0Fu) | ((v & 15u) << 4)) : ((mem[i >> 1] & 0xF0u) | (v & 15u)));
                    }
                    for (u32 y = 0; y < ph; ++y)
                        for (u32 x = 0; x < pw; ++x)
                            o.tab[y * pw + x] |= static_cast<u16>(readFn(mem.data(), 0u, pw / 64u, x, y) << shift);
                }
            };
            build(GS_PSM_CT32, 64, 32, 32, ReadCT32);
            build(GS_PSM_Z32, 64, 32, 32, ReadZ32);
            build(GS_PSM_CT16, 64, 64, 16, ReadCT16);
            build(GS_PSM_CT16S, 64, 64, 16, ReadCT16S);
            build(GS_PSM_Z16, 64, 64, 16, ReadZ16);
            build(GS_PSM_Z16S, 64, 64, 16, ReadZ16S);
            build(GS_PSM_T8, 128, 64, 8, ReadP8);
            build(GS_PSM_T4, 128, 128, 4, ReadP4);
            for (u32 p : {u32(GS_PSM_CT24), u32(GS_PSM_T8H), u32(GS_PSM_T4HL), u32(GS_PSM_T4HH)})
                l[p] = l[GS_PSM_CT32];
            l[GS_PSM_Z24] = l[GS_PSM_Z32];
        }
    };
    const Layouts &layouts()
    {
        static const Layouts s;
        return s;
    }

    void addPages(PageSet &set, u32 psm, u32 bp, u32 bw, int x0, int y0, int x1, int y1)
    {
        const Layout &l = layouts().l[psm & 63u];
        if (!l.pw || x1 < x0 || y1 < y0)
            return;
        if ((bp & 31u) && static_cast<u32>(y1) < l.ph && static_cast<u32>(x1) < l.pw)
        {
            // Small pictures that do not start on a page: look at the blocks, or a neighbour page is blamed for nothing.
            const u32 block = l.pixels / 32u;
            const u32 sx = l.bits == 32u || l.bits == 16u ? (l.bits == 32u ? 8u : 16u) : l.bits == 8u ? 16u : 32u, sy = block / sx;
            for (u32 y = static_cast<u32>(y0) / sy * sy; y <= static_cast<u32>(y1); y += sy)
                for (u32 x = static_cast<u32>(x0) / sx * sx; x <= static_cast<u32>(x1); x += sx)
                    set.set(((bp + l.row(y)[x] / block) >> 5) & 511u);
            return;
        }
        for (u32 py = static_cast<u32>(y0) / l.ph; py <= static_cast<u32>(y1) / l.ph; ++py)
            for (u32 px = static_cast<u32>(x0) / l.pw; px <= static_cast<u32>(x1) / l.pw; ++px)
            {
                const u32 p = (bp >> 5) + py * ((bw * 64u) / l.pw) + px;
                set.set(p & 511u);
                if (bp & 31u)
                    set.set((p + 1u) & 511u);
            }
    }

    struct Texture
    {
        std::vector<u32> texels;
        u64 lastUse = 0;
        u32 layer = 0, gen = 0, x = 0, y = 0; // place in the GPU's atlas
    };

    // Everything a draw needs that does not change from primitive to primitive.
    struct State
    {
        GSDrawState gs;
        std::shared_ptr<Texture> tex;
        const u32 *texels = nullptr;
        u32 texW = 0;
        int sizeU = 0, sizeV = 0;
        u8 wrapU = 0, wrapV = 0;
        int minU = 0, maxU = 0, minV = 0, maxV = 0;
        bool textured = false, persp = false, gouraud = false, fog = false, linear = false;
        u8 tfx = 0, tcc = 0;
        const Layout *fl = nullptr, *zl = nullptr;
        u32 fpsm = 0, zpsm = 0, fbase = 0, zbase = 0, fbw = 0; // bases in pixels of the format
        bool f16 = false, z16 = false;
        u32 zmax = 0xFFFFFFFFu;
        u8 ztst = 1, atst = 1, aref = 0, afail = 0;
        bool date = false, datm = false, blend = false, pabe = false, wrapColor = false, zwrite = false, fwrite = true, fba = false;
        u8 ba = 0, bb = 0, bc = 0, bd = 0, fix = 0;
        u32 fbmsk = 0;
        bool needDest = false;
    };

    struct Prim
    {
        u32 state;
        i32 x0, y0, x1, y1; // inclusive, already clipped
        bool sprite;
        // edges: inside when ec + ea*px + eb*py >= 0 (pixels)
        i64 ea[3], eb[3], ec[3];
        // attribute = b + dx*px + dy*py
        struct Plane
        {
            float b, dx, dy;
        };
        Plane r, g, bl, a, fog, u, v, q;
        double z0, zdx, zdy;
    };

    constexpr int kBand = 16;
    constexpr int kChunk = 64;

    inline u64 spread(u32 c) { return (c & 0x00FF00FFu) | (static_cast<u64>((c >> 8) & 0x00FF00FFu) << 32); }
    inline u32 pack(u64 v) { return static_cast<u32>(v & 0x00FF00FFu) | (static_cast<u32>((v >> 32) & 0x00FF00FFu) << 8); }

    inline int wrapCoord(int c, int size, u8 mode, int mn, int mx)
    {
        switch (mode)
        {
        case 0: return c & (size - 1);
        case 1: return c < 0 ? 0 : (c >= size ? size - 1 : c);
        case 2: return c < mn ? mn : (c > mx ? mx : c);
        default: return (c & mn) | mx;
        }
    }

    // A run of up to 64 pixels, all in the same 64-pixel page column.
    void drawChunk(u8 *vram, const State &s, const Prim &p, int y, int x0, int n, const u16 *frow, u32 fpage, const u16 *zrow, u32 zpage)
    {
        alignas(16) u8 mask[kChunk], zmaskw[kChunk], keepA[kChunk];
        alignas(16) u32 zi[kChunk];
        alignas(16) i32 cr[kChunk], cg[kChunk], cb[kChunk], ca[kChunk];
        alignas(16) u32 tex[kChunk];
        alignas(16) u32 dst[kChunk];
        const u16 *fo = frow + (x0 & 63);
        const u16 *zo = zrow + (x0 & 63);
        constexpr u32 kMask32 = (GSMem::MEMORY_SIZE / 4u) - 1u, kMask16 = (GSMem::MEMORY_SIZE / 2u) - 1u;
        u32 *v32 = reinterpret_cast<u32 *>(vram);
        u16 *v16 = reinterpret_cast<u16 *>(vram);
        const float fx0 = static_cast<float>(x0), fy = static_cast<float>(y);

        std::memset(mask, 0xFF, sizeof(mask));
        if (s.ztst >= 2u || s.zwrite)
        {
            const double zl = p.z0 + p.zdx * x0 + p.zdy * y + 0.5, zmax = static_cast<double>(s.zmax);
            if (p.zdx == 0.0)
            {
                const u32 z = zl <= 0.0 ? 0u : zl >= zmax ? s.zmax : static_cast<u32>(zl);
                for (int i = 0; i < n; ++i)
                    zi[i] = z;
            }
            else
                for (int i = 0; i < n; ++i)
                {
                    double z = zl + p.zdx * i;
                    z = z < 0.0 ? 0.0 : z;
                    z = z > zmax ? zmax : z;
                    zi[i] = static_cast<u32>(z);
                }
        }
        if (s.ztst >= 2u)
        {
            u32 any = 0;
            const bool ge = s.ztst == 2u;
            if (s.z16)
                for (int i = 0; i < n; ++i)
                {
                    const u32 d = v16[(zpage + zo[i]) & kMask16];
                    mask[i] = (ge ? zi[i] >= d : zi[i] > d) ? 0xFF : 0;
                    any |= mask[i];
                }
            else
                for (int i = 0; i < n; ++i)
                {
                    const u32 d = v32[(zpage + zo[i]) & kMask32] & s.zmax;
                    mask[i] = (ge ? zi[i] >= d : zi[i] > d) ? 0xFF : 0;
                    any |= mask[i];
                }
            if (!any)
                return;
        }

        auto clamp255 = [](i32 v) { return v < 0 ? 0 : (v > 255 ? 255 : v); };
        if (s.gouraud)
        {
            auto run = [&](const Prim::Plane &pl, i32 *out)
            {
                const float base = pl.b + pl.dx * fx0 + pl.dy * fy + 0.0005f;
                for (int i = 0; i < n; ++i)
                    out[i] = clamp255(static_cast<i32>(base + pl.dx * static_cast<float>(i)));
            };
            run(p.r, cr);
            run(p.g, cg);
            run(p.bl, cb);
            run(p.a, ca);
        }
        else
        {
            const i32 r = static_cast<i32>(p.r.b), g = static_cast<i32>(p.g.b), b = static_cast<i32>(p.bl.b), a = static_cast<i32>(p.a.b);
            for (int i = 0; i < n; ++i)
            {
                cr[i] = r;
                cg[i] = g;
                cb[i] = b;
                ca[i] = a;
            }
        }

        if (s.textured)
        {
            alignas(16) i32 iu[kChunk], iv[kChunk]; // 28.4 texels
            const float u0 = p.u.b + p.u.dx * fx0 + p.u.dy * fy, v0 = p.v.b + p.v.dx * fx0 + p.v.dy * fy;
            const float bias = s.linear ? -8.0f : 0.0f;
            if (s.persp)
            {
                const float q0 = p.q.b + p.q.dx * fx0 + p.q.dy * fy;
                for (int i = 0; i < n; ++i)
                {
                    const float fi = static_cast<float>(i);
                    const float iq = 16.0f / (q0 + p.q.dx * fi);
                    iu[i] = static_cast<i32>(std::floor((u0 + p.u.dx * fi) * iq + bias));
                    iv[i] = static_cast<i32>(std::floor((v0 + p.v.dx * fi) * iq + bias));
                }
            }
            else
                for (int i = 0; i < n; ++i)
                {
                    const float fi = static_cast<float>(i);
                    iu[i] = static_cast<i32>(std::floor((u0 + p.u.dx * fi) * 16.0f + bias));
                    iv[i] = static_cast<i32>(std::floor((v0 + p.v.dx * fi) * 16.0f + bias));
                }
            const u32 *t = s.texels;
            const u32 w = s.texW;
            for (int i = 0; i < n; ++i)
            {
                if (!mask[i])
                {
                    tex[i] = 0;
                    continue;
                }
                const int u = iu[i] >> 4, v = iv[i] >> 4;
                const u32 uA = static_cast<u32>(wrapCoord(u, s.sizeU, s.wrapU, s.minU, s.maxU));
                const u32 *rA = t + static_cast<u32>(wrapCoord(v, s.sizeV, s.wrapV, s.minV, s.maxV)) * w;
                if (!s.linear)
                {
                    tex[i] = rA[uA];
                    continue;
                }
                const u32 uB = static_cast<u32>(wrapCoord(u + 1, s.sizeU, s.wrapU, s.minU, s.maxU));
                const u32 *rB = t + static_cast<u32>(wrapCoord(v + 1, s.sizeV, s.wrapV, s.minV, s.maxV)) * w;
                const u32 fu = static_cast<u32>(iu[i]) & 15u, fv = static_cast<u32>(iv[i]) & 15u;
                const u32 w11 = fu * fv, w10 = (fu << 4) - w11, w01 = (fv << 4) - w11, w00 = 256u - w11 - w10 - w01;
                const u64 c = spread(rA[uA]) * w00 + spread(rA[uB]) * w10 + spread(rB[uA]) * w01 + spread(rB[uB]) * w11;
                tex[i] = pack(c >> 8);
            }
            switch (s.tfx)
            {
            case 0:
                if (s.tcc)
                    for (int i = 0; i < n; ++i)
                        ca[i] = std::min<i32>((static_cast<i32>(tex[i] >> 24) * ca[i]) >> 7, 255);
                for (int i = 0; i < n; ++i)
                {
                    cr[i] = std::min<i32>((static_cast<i32>(tex[i] & 255u) * cr[i]) >> 7, 255);
                    cg[i] = std::min<i32>((static_cast<i32>((tex[i] >> 8) & 255u) * cg[i]) >> 7, 255);
                    cb[i] = std::min<i32>((static_cast<i32>((tex[i] >> 16) & 255u) * cb[i]) >> 7, 255);
                }
                break;
            case 1:
                for (int i = 0; i < n; ++i)
                {
                    cr[i] = static_cast<i32>(tex[i] & 255u);
                    cg[i] = static_cast<i32>((tex[i] >> 8) & 255u);
                    cb[i] = static_cast<i32>((tex[i] >> 16) & 255u);
                }
                if (s.tcc)
                    for (int i = 0; i < n; ++i)
                        ca[i] = static_cast<i32>(tex[i] >> 24);
                break;
            default:
                for (int i = 0; i < n; ++i)
                {
                    const i32 va = ca[i], ta = static_cast<i32>(tex[i] >> 24);
                    cr[i] = std::min<i32>(((static_cast<i32>(tex[i] & 255u) * cr[i]) >> 7) + va, 255);
                    cg[i] = std::min<i32>(((static_cast<i32>((tex[i] >> 8) & 255u) * cg[i]) >> 7) + va, 255);
                    cb[i] = std::min<i32>(((static_cast<i32>((tex[i] >> 16) & 255u) * cb[i]) >> 7) + va, 255);
                    if (s.tcc)
                        ca[i] = s.tfx == 2u ? std::min<i32>(ta + va, 255) : ta;
                }
                break;
            }
        }

        if (s.fog)
        {
            const float f0 = p.fog.b + p.fog.dx * fx0 + p.fog.dy * fy;
            const i32 fr = s.gs.fogR, fg = s.gs.fogG, fb = s.gs.fogB;
            for (int i = 0; i < n; ++i)
            {
                const i32 f = clamp255(static_cast<i32>(f0 + p.fog.dx * static_cast<float>(i)));
                cr[i] = ((f * cr[i]) >> 8) + (((255 - f) * fr) >> 8);
                cg[i] = ((f * cg[i]) >> 8) + (((255 - f) * fg) >> 8);
                cb[i] = ((f * cb[i]) >> 8) + (((255 - f) * fb) >> 8);
            }
        }

        // mask: colour is written; zmaskw: depth is written; keepA: destination alpha survives (AFAIL=RGB_ONLY)
        const bool rgbOnly = s.atst != 1u && s.afail == 3u && s.fpsm == GS_PSM_CT32;
        std::memcpy(zmaskw, mask, sizeof(mask));
        if (s.atst != 1u)
        {
            alignas(16) u8 pass[kChunk];
            const i32 ref = s.aref;
            switch (s.atst)
            {
            case 0: std::memset(pass, 0, sizeof(pass)); break;
            case 2: for (int i = 0; i < n; ++i) pass[i] = ca[i] < ref ? 0xFF : 0; break;
            case 3: for (int i = 0; i < n; ++i) pass[i] = ca[i] <= ref ? 0xFF : 0; break;
            case 4: for (int i = 0; i < n; ++i) pass[i] = ca[i] == ref ? 0xFF : 0; break;
            case 5: for (int i = 0; i < n; ++i) pass[i] = ca[i] >= ref ? 0xFF : 0; break;
            case 6: for (int i = 0; i < n; ++i) pass[i] = ca[i] > ref ? 0xFF : 0; break;
            default: for (int i = 0; i < n; ++i) pass[i] = ca[i] != ref ? 0xFF : 0; break;
            }
            for (int i = 0; i < n; ++i)
            {
                keepA[i] = static_cast<u8>(~pass[i]);
                if (s.afail == 0u || s.afail == 2u)
                    mask[i] &= pass[i];
                if (s.afail != 2u)
                    zmaskw[i] &= pass[i];
            }
        }

        if (s.needDest)
        {
            if (s.f16)
                for (int i = 0; i < n; ++i)
                {
                    const u32 c = v16[(fpage + fo[i]) & kMask16];
                    dst[i] = ((c & 31u) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | ((c & 0x8000u) << 16);
                }
            else
                for (int i = 0; i < n; ++i)
                    dst[i] = v32[(fpage + fo[i]) & kMask32];
            if (s.date)
                for (int i = 0; i < n; ++i)
                {
                    const u8 ok = ((dst[i] >> 31) != 0u) == s.datm ? 0xFF : 0;
                    mask[i] &= ok;
                    zmaskw[i] &= ok;
                }
            if (s.blend)
            {
                const i32 ka1 = s.ba == 0 ? -1 : 0, ka2 = s.ba == 1 ? -1 : 0, kb1 = s.bb == 0 ? -1 : 0, kb2 = s.bb == 1 ? -1 : 0;
                const i32 kd1 = s.bd == 0 ? -1 : 0, kd2 = s.bd == 1 ? -1 : 0, kc1 = s.bc == 0 ? -1 : 0, kc2 = s.bc == 1 ? -1 : 0;
                const i32 kfix = s.bc >= 2 ? s.fix : 0;
                const bool rgb24 = s.fpsm == GS_PSM_CT24 || s.fpsm == GS_PSM_Z24;
                const i32 lim = s.wrapColor ? 0 : -1, pabe = s.pabe ? -1 : 0;
                for (int i = 0; i < n; ++i)
                {
                    const i32 da = rgb24 ? 0x80 : static_cast<i32>(dst[i] >> 24);
                    const i32 c = (ca[i] & kc1) | (da & kc2) | kfix;
                    const i32 off = pabe & ((ca[i] >> 7) - 1); // all ones: alpha below 0x80 keeps the source
                    auto one = [&](i32 cs, i32 cd)
                    {
                        const i32 o = ((((((cs & ka1) | (cd & ka2)) - ((cs & kb1) | (cd & kb2))) * c) >> 7) + ((cs & kd1) | (cd & kd2)));
                        const i32 m = (o < 0 ? 0 : (o > 255 ? 255 : o));
                        const i32 r = (m & lim) | (o & 255 & ~lim);
                        return (cs & off) | (r & ~off);
                    };
                    cr[i] = one(cr[i], static_cast<i32>(dst[i] & 255u));
                    cg[i] = one(cg[i], static_cast<i32>((dst[i] >> 8) & 255u));
                    cb[i] = one(cb[i], static_cast<i32>((dst[i] >> 16) & 255u));
                }
            }
        }

        if (s.fwrite)
        {
            alignas(16) u32 out[kChunk];
            const u32 orA = s.fba ? 0x80000000u : 0u;
            for (int i = 0; i < n; ++i)
                out[i] = static_cast<u32>(cr[i]) | (static_cast<u32>(cg[i]) << 8) | (static_cast<u32>(cb[i]) << 16) | (static_cast<u32>(ca[i]) << 24) | orA;
            if (s.fbmsk || rgbOnly)
                for (int i = 0; i < n; ++i)
                {
                    const u32 k = s.fbmsk | ((rgbOnly && keepA[i]) ? 0xFF000000u : 0u);
                    out[i] = (out[i] & ~k) | (dst[i] & k);
                }
            if (s.f16)
            {
                for (int i = 0; i < n; ++i)
                    if (mask[i])
                        v16[(fpage + fo[i]) & kMask16] = static_cast<u16>(((out[i] >> 3) & 0x1Fu) | ((out[i] >> 6) & 0x3E0u) | ((out[i] >> 9) & 0x7C00u) | ((out[i] >> 16) & 0x8000u));
            }
            else
                for (int i = 0; i < n; ++i)
                    if (mask[i])
                        v32[(fpage + fo[i]) & kMask32] = out[i];
        }
        if (s.zwrite)
        {
            if (s.z16)
            {
                for (int i = 0; i < n; ++i)
                    if (zmaskw[i])
                        v16[(zpage + zo[i]) & kMask16] = static_cast<u16>(zi[i]);
            }
            else
            {
                const u32 keep = ~s.zmax;
                for (int i = 0; i < n; ++i)
                    if (zmaskw[i])
                    {
                        u32 &d = v32[(zpage + zo[i]) & kMask32];
                        d = (d & keep) | zi[i];
                    }
            }
        }
    }

    inline i64 floorDiv(i64 a, i64 b) // b > 0
    {
        const i64 q = a / b;
        return (a % b) < 0 ? q - 1 : q;
    }

    void drawLines(u8 *vram, const State &s, const Prim &p, int ya, int yb)
    {
        for (int y = ya; y <= yb; ++y)
        {
            int xa = p.x0, xb = p.x1;
            if (!p.sprite)
            {
                bool empty = false;
                for (int e = 0; e < 3; ++e)
                {
                    const i64 c = p.ec[e] + p.eb[e] * y, a = p.ea[e];
                    if (a > 0)
                        xa = static_cast<int>(std::max<i64>(xa, -floorDiv(c, a)));
                    else if (a < 0)
                        xb = static_cast<int>(std::min<i64>(xb, floorDiv(c, -a)));
                    else if (c < 0)
                        empty = true;
                }
                if (empty || xa > xb)
                    continue;
            }
            const u16 *frow = s.fl->row(static_cast<u32>(y));
            const u16 *zrow = s.zl->row(static_cast<u32>(y));
            const u32 fpr = s.fl->pageRow(s.fbw, static_cast<u32>(y)), zpr = s.zl->pageRow(s.fbw, static_cast<u32>(y));
            for (int x = xa; x <= xb;)
            {
                const int end = std::min(xb, x | 63);
                const u32 col = static_cast<u32>(x) >> 6;
                drawChunk(vram, s, p, y, x, end - x + 1, frow, s.fbase + (fpr + col) * s.fl->pixels, zrow, s.zbase + (zpr + col) * s.zl->pixels);
                x = end + 1;
            }
        }
    }

    bool clipRect(Prim &p, const GSScissorReg &sc)
    {
        p.x0 = std::max<int>(p.x0, sc.x0);
        p.y0 = std::max<int>(p.y0, sc.y0);
        p.x1 = std::min<int>(p.x1, std::min<int>(sc.x1, 2047));
        p.y1 = std::min<int>(p.y1, std::min<int>(sc.y1, 2047));
        return p.x0 <= p.x1 && p.y0 <= p.y1;
    }

    bool setupTriangle(Prim &p, const State &s, const GSVertex *v)
    {
        const GSContext &c = s.gs.context;
        i64 X[3], Y[3];
        for (int i = 0; i < 3; ++i)
        {
            X[i] = static_cast<i64>(std::lround(v[i].x * 16.0f)) - c.xyoffset.ofx;
            Y[i] = static_cast<i64>(std::lround(v[i].y * 16.0f)) - c.xyoffset.ofy;
        }
        const i64 area = (X[1] - X[0]) * (Y[2] - Y[0]) - (Y[1] - Y[0]) * (X[2] - X[0]);
        if (area == 0)
            return false;
        p.sprite = false;
        p.x0 = static_cast<i32>((std::min({X[0], X[1], X[2]}) + 15) >> 4);
        p.y0 = static_cast<i32>((std::min({Y[0], Y[1], Y[2]}) + 15) >> 4);
        p.x1 = static_cast<i32>(std::max({X[0], X[1], X[2]}) >> 4);
        p.y1 = static_cast<i32>(std::max({Y[0], Y[1], Y[2]}) >> 4);
        if (!clipRect(p, c.scissor))
            return false;
        const int order[4] = {0, area > 0 ? 1 : 2, area > 0 ? 2 : 1, 0};
        for (int e = 0; e < 3; ++e)
        {
            const i64 ax = X[order[e]], ay = Y[order[e]], dx = X[order[e + 1]] - ax, dy = Y[order[e + 1]] - ay;
            const bool inclusive = dy < 0 || (dy == 0 && dx > 0);
            p.ea[e] = -dy * 16;
            p.eb[e] = dx * 16;
            p.ec[e] = dy * ax - dx * ay - (inclusive ? 0 : 1);
        }
        const double k = 16.0 / static_cast<double>(area);
        const double e1x = static_cast<double>(X[1] - X[0]), e1y = static_cast<double>(Y[1] - Y[0]);
        const double e2x = static_cast<double>(X[2] - X[0]), e2y = static_cast<double>(Y[2] - Y[0]);
        const double ox = static_cast<double>(X[0]) / 16.0, oy = static_cast<double>(Y[0]) / 16.0;
        auto slope = [&](double a0, double a1, double a2, double &b, double &dx, double &dy)
        {
            const double d1 = a1 - a0, d2 = a2 - a0;
            dx = (d1 * e2y - d2 * e1y) * k;
            dy = (d2 * e1x - d1 * e2x) * k;
            b = a0 - dx * ox - dy * oy;
        };
        auto plane = [&](Prim::Plane &o, double a0, double a1, double a2)
        {
            double b, dx, dy;
            slope(a0, a1, a2, b, dx, dy);
            o = {static_cast<float>(b), static_cast<float>(dx), static_cast<float>(dy)};
        };
        slope(v[0].z, v[1].z, v[2].z, p.z0, p.zdx, p.zdy);
        if (s.gouraud)
        {
            plane(p.r, v[0].r, v[1].r, v[2].r);
            plane(p.g, v[0].g, v[1].g, v[2].g);
            plane(p.bl, v[0].b, v[1].b, v[2].b);
            plane(p.a, v[0].a, v[1].a, v[2].a);
        }
        else
        {
            p.r = {static_cast<float>(v[2].r), 0, 0};
            p.g = {static_cast<float>(v[2].g), 0, 0};
            p.bl = {static_cast<float>(v[2].b), 0, 0};
            p.a = {static_cast<float>(v[2].a), 0, 0};
        }
        if (s.fog)
            plane(p.fog, v[0].fog, v[1].fog, v[2].fog);
        if (s.textured && s.persp)
        {
            const double w = s.gs.textureWidth, h = s.gs.textureHeight;
            plane(p.u, v[0].s * w, v[1].s * w, v[2].s * w);
            plane(p.v, v[0].t * h, v[1].t * h, v[2].t * h);
            plane(p.q, v[0].q, v[1].q, v[2].q);
        }
        else if (s.textured)
        {
            plane(p.u, v[0].u / 16.0, v[1].u / 16.0, v[2].u / 16.0);
            plane(p.v, v[0].v / 16.0, v[1].v / 16.0, v[2].v / 16.0);
        }
        return true;
    }

    bool setupSprite(Prim &p, const State &s, const GSVertex *v)
    {
        const GSContext &c = s.gs.context;
        const int X0 = static_cast<int>(std::lround(v[0].x * 16.0f)) - c.xyoffset.ofx, Y0 = static_cast<int>(std::lround(v[0].y * 16.0f)) - c.xyoffset.ofy;
        const int X1 = static_cast<int>(std::lround(v[1].x * 16.0f)) - c.xyoffset.ofx, Y1 = static_cast<int>(std::lround(v[1].y * 16.0f)) - c.xyoffset.ofy;
        if (X0 == X1 || Y0 == Y1)
            return false;
        p.sprite = true;
        p.x0 = (std::min(X0, X1) + 15) >> 4;
        p.y0 = (std::min(Y0, Y1) + 15) >> 4;
        p.x1 = ((std::max(X0, X1) + 15) >> 4) - 1;
        p.y1 = ((std::max(Y0, Y1) + 15) >> 4) - 1;
        if (!clipRect(p, c.scissor))
            return false;
        p.z0 = v[1].z;
        p.zdx = p.zdy = 0.0;
        p.r = {static_cast<float>(v[1].r), 0, 0};
        p.g = {static_cast<float>(v[1].g), 0, 0};
        p.bl = {static_cast<float>(v[1].b), 0, 0};
        p.a = {static_cast<float>(v[1].a), 0, 0};
        p.fog = {static_cast<float>(v[1].fog), 0, 0};
        if (s.textured)
        {
            double u0 = v[0].u / 16.0, v0 = v[0].v / 16.0, u1 = v[1].u / 16.0, v1 = v[1].v / 16.0;
            if (!s.gs.prim.fst)
            {
                const double q0 = fabsQ(v[0].q), q1 = fabsQ(v[1].q);
                u0 = v[0].s / q0 * s.gs.textureWidth;
                v0 = v[0].t / q0 * s.gs.textureHeight;
                u1 = v[1].s / q1 * s.gs.textureWidth;
                v1 = v[1].t / q1 * s.gs.textureHeight;
            }
            const double du = (u1 - u0) * 16.0 / (X1 - X0), dv = (v1 - v0) * 16.0 / (Y1 - Y0);
            p.u = {static_cast<float>(u0 - du * X0 / 16.0), static_cast<float>(du), 0};
            p.v = {static_cast<float>(v0 - dv * Y0 / 16.0), 0, static_cast<float>(dv)};
        }
        return true;
    }
}
