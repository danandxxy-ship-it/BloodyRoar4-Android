// arm64 code generator for the VU1 programs decoded in ps2_vu1_fast.inl (included there, inside namespace vufast).
// Everything a block can know ahead of time is worked out while compiling: stalls between its pairs, which registers are
// already free of infinities, when Q is ready. A block is compiled for the three pairs that ran before it (they can stall
// its first ones), so the cycle counts are the interpreter's, not an approximation. Rare instructions call the handlers.
//
// x19 Ctx, x20 cycle of the current time base, x21..x23 cycles of earlier pairs, x24 cycle when Q is ready, w25 VI value
// before the last integer write, x26 VU data, w27 branch condition, x28 Pair table, s8 Q, s9 next Q, v30/v31 limits.

#include <sys/mman.h>
#include <unordered_map>

struct Jit
{
    static constexpr size_t kSize = 24u << 20;
    static constexpr uint16_t kNone = 0xFFFF;
    enum Exit : uint32_t { EX_END, EX_JUMP, EX_BAD };

    struct Key
    {
        uint16_t pc, l[3];
        bool kick;
        bool operator==(const Key &o) const { return pc == o.pc && l[0] == o.l[0] && l[1] == o.l[1] && l[2] == o.l[2] && kick == o.kick; }
    };
    struct KeyHash
    {
        size_t operator()(const Key &k) const
        {
            uint64_t h = k.pc | uint64_t(k.l[0]) << 12 | uint64_t(k.l[1]) << 28 | uint64_t(k.l[2]) << 44 | uint64_t(k.kick) << 62;
            return size_t((h * 0x9E3779B97F4A7C15ull) >> 20);
        }
    };
    struct Prog
    {
        std::unordered_map<Key, uint32_t *, KeyHash> blocks;
    };

    uint32_t *base = nullptr, *out = nullptr, *enterCode = nullptr, *exitCode = nullptr;
    bool ok = false;
    uint64_t blocks = 0, calls[64] = {};
    std::vector<Key> keys; // exit points, by index

    // ---- assembler -----------------------------------------------------------------------------------------------------
    void e(uint32_t w) { *out++ = w; }
    void ldrx(int t, int n, uint32_t o) { e(0xF9400000u | (o / 8) << 10 | n << 5 | t); }
    void strx(int t, int n, uint32_t o) { e(0xF9000000u | (o / 8) << 10 | n << 5 | t); }
    void ldrw(int t, int n, uint32_t o) { e(0xB9400000u | (o / 4) << 10 | n << 5 | t); }
    void strw(int t, int n, uint32_t o) { e(0xB9000000u | (o / 4) << 10 | n << 5 | t); }
    void ldrs(int t, int n, uint32_t o) { e(0xBD400000u | (o / 4) << 10 | n << 5 | t); }
    void strs(int t, int n, uint32_t o) { e(0xBD000000u | (o / 4) << 10 | n << 5 | t); }
    void ldrq(int t, int n, uint32_t o) { e(0x3DC00000u | (o / 16) << 10 | n << 5 | t); }
    void strq(int t, int n, uint32_t o) { e(0x3D800000u | (o / 16) << 10 | n << 5 | t); }
    void addx(int d, int n, uint32_t i) { e(0x91000000u | i << 10 | n << 5 | d); }
    void addw(int d, int n, int32_t i) { e((i < 0 ? 0x51000000u | uint32_t(-i) << 10 : 0x11000000u | uint32_t(i) << 10) | n << 5 | d); }
    void rrr(uint32_t op, int d, int n, int m) { e(op | m << 16 | n << 5 | d); }
    void movx(int d, int m) { e(0xAA0003E0u | m << 16 | d); }
    void movw(int d, int m) { e(0x2A0003E0u | m << 16 | d); }
    void sxth(int d, int n) { e(0x13003C00u | n << 5 | d); }
    void uxth(int d, int n) { e(0x53003C00u | n << 5 | d); }
    void immw(int d, uint32_t v)
    {
        if (v >= 0xFFFF0000u) { e(0x12800000u | (~v & 0xFFFFu) << 5 | d); return; }
        e(0x52800000u | (v & 0xFFFFu) << 5 | d);
        if (v >> 16) e(0x72A00000u | (v >> 16) << 5 | d);
    }
    void immx(int d, uint64_t v)
    {
        e(0xD2800000u | uint32_t(v & 0xFFFF) << 5 | d);
        for (uint32_t h = 1; h < 4; ++h) if ((v >> (16 * h)) & 0xFFFF) e(0xF2800000u | h << 21 | uint32_t((v >> (16 * h)) & 0xFFFF) << 5 | d);
    }
    void maxx(int d, int n, int m) { e(0xEB00001Fu | m << 16 | n << 5); e(0x9A800000u | m << 16 | 8u << 12 | n << 5 | d); } // unsigned max
    void vmov(int d, int n) { if (d != n) e(0x4EA01C00u | n << 16 | n << 5 | d); }
    void dup(int d, int n, int i) { e(0x4E000400u | (i << 3 | 4) << 16 | n << 5 | d); }
    void dupw(int d, int n) { e(0x4E040C00u | n << 5 | d); }
    void dups(int d, int n, int i) { e(0x5E000400u | (i << 3 | 4) << 16 | n << 5 | d); } // s register from a lane
    void ins(int d, int di, int n, int si) { e(0x6E000400u | (di << 3 | 4) << 16 | (si << 2) << 11 | n << 5 | d); }
    void umov(int d, int n, int i) { e(0x0E003C00u | (i << 3 | 4) << 16 | n << 5 | d); }
    void branchTo(uint32_t *from, const uint32_t *to) { *from = 0x14000000u | (uint32_t(to - from) & 0x3FFFFFFu); }
    void b(const uint32_t *to) { branchTo(out, to); ++out; }
    void call(const void *f) { immx(9, reinterpret_cast<uint64_t>(f)); e(0xD63F0000u | 9 << 5); }

    static constexpr uint32_t off(size_t v) { return uint32_t(v); }
#define CO(f) off(offsetof(Ctx, f))

    // ---- one block -----------------------------------------------------------------------------------------------------
    static constexpr int ACC = 33, CLAMP = 64;
    struct Reg { int key = -1; uint32_t use = 0; bool pin = false; };
    Reg regs[32];
    uint32_t useTick = 0;
    uint8_t clean[34] = {};  // lanes known to be neither infinity nor NaN nor denormal
    bool noInPlace = false;  // the old value of the register being written is still needed

    static bool usable(int r) { return r < 8 || (r >= 10 && r < 28); }
    int temp()
    {
        int best = -1;
        for (int r = 0; r < 28; ++r)
        {
            if (!usable(r) || regs[r].pin) continue;
            if (regs[r].key < 0) { best = r; break; }
            if (best < 0 || regs[r].use < regs[best].use) best = r;
        }
        regs[best] = Reg{-1, ++useTick, true};
        return best;
    }
    void unpin() { for (Reg &r : regs) r.pin = false; }
    void forget() { for (Reg &r : regs) r = Reg{}; }
    int find(int key) { for (int r = 0; r < 28; ++r) if (usable(r) && regs[r].key == key) { regs[r].use = ++useTick; regs[r].pin = true; return r; } return -1; }
    void drop(int key) { for (Reg &r : regs) if (r.key == key) r.key = -1; }
    static uint32_t vfAt(int key) { return key == ACC ? CO(acc) : CO(vf) + uint32_t(key) * 16u; }
    int raw(int key)
    {
        int r = find(key);
        if (r >= 0) return r;
        r = temp();
        ldrq(r, 19, vfAt(key));
        regs[r].key = key;
        return r;
    }
    int operand(int key, uint32_t lanes) // as a number the VU's multipliers accept
    {
        if ((clean[key] & lanes) == lanes) return raw(key);
        int r = find(key | CLAMP);
        if (r >= 0) return r;
        const int s = raw(key);
        r = temp();
        rrr(0x4EA06C00u, r, s, 30); // smin
        rrr(0x6EA06C00u, r, r, 31); // umin
        regs[r].key = key | CLAMP;
        return r;
    }
    // the result in register v (free to change when owned) becomes the lanes m of a VF register or the accumulator
    void write(int key, int v, uint32_t m, bool owned, uint8_t cleanLanes)
    {
        if (key == 32 || key == 0 || !m) return;
        int r;
        if (m == 15)
        {
            if (owned) r = v;
            else { r = temp(); vmov(r, v); }
        }
        else
        {
            const int old = raw(key);
            if (__builtin_popcount(m) == 3 && owned)
            {
                for (int i = 0; i < 4; ++i) if (!(m & (8 >> i))) ins(v, i, old, i);
                r = v;
            }
            else
            {
                r = old;
                if (noInPlace) { r = temp(); vmov(r, old); }
                for (int i = 0; i < 4; ++i) if (m & (8 >> i)) ins(r, i, v, i);
            }
        }
        drop(key); drop(key | CLAMP);
        regs[r].key = key;
        strq(r, 19, vfAt(key));
        clean[key] = uint8_t((clean[key] & ~m) | (cleanLanes & m));
    }

    // time
    int32_t now = 0;                                 // cycle of the current pair, from x20
    struct Past { uint16_t pc = kNone; bool rel = false; int32_t at = 0; int reg = -1; } past[3]; // [0] = the pair before this one
    enum { Q_UNKNOWN, Q_DONE, Q_AT } qState = Q_UNKNOWN;
    int32_t qAt = 0;
    void cycleTo(int r) { if (now) addx(r, 20, uint32_t(now)); else movx(r, 20); }
    void keepPast() // x20 is about to change: the cycles of earlier pairs go to registers
    {
        for (Past &p : past)
            if (p.pc != kNone && p.rel)
            {
                int reg = 21;
                for (; reg < 24; ++reg) if (reg != past[0].reg && reg != past[1].reg && reg != past[2].reg) break;
                if (p.at >= 0) addx(reg, 20, uint32_t(p.at)); else e(0xD1000000u | uint32_t(-p.at) << 10 | 20 << 5 | uint32_t(reg));
                p.rel = false; p.reg = reg;
            }
    }
    void newBase(int r) { movx(20, r); now = 0; if (qState == Q_AT) qState = Q_UNKNOWN; }

    void callHandler(Fn f, uint32_t pc, const char *)
    {
        cycleTo(9); strx(9, 19, CO(cyc));
        movx(0, 19);
        const uint32_t o = pc * uint32_t(sizeof(Pair));
        immw(9, o); rrr(0x8B000000u, 1, 28, 9);
        call(reinterpret_cast<const void *>(f));
        ldrq(30, 19, CO(kS)); ldrq(31, 19, CO(kU));
        forget();
    }

    static bool setsVi(const Pair &p) { return p.lo == lqi || p.lo == lqd || p.lo == sqi || p.lo == sqd || p.lo == iaddi || p.lo == iadd || p.lo == isub || p.lo == iand_ || p.lo == ior_ || p.lo == mtir; }
    static uint32_t viSet(const Pair &p)
    {
        if (p.lo == lqi || p.lo == lqd) return p.is;
        if (p.lo == sqi || p.lo == sqd) return p.it;
        return setsVi(p) ? p.id : 0u;
    }
    static bool readsOldVi(const Pair &branch, const Pair &before)
    {
        const uint32_t r = viSet(before);
        return branch.branch && r && r < 16 && (branch.viRead >> r & 1);
    }

    void storeVi(int reg, int newW) // newW: result, not yet sign extended; w10 = old value
    {
        sxth(newW, newW);
        movw(25, 10);
        strw(newW, 19, CO(vi) + uint32_t(reg) * 4u);
    }
    void vi(int w, int reg) { if (reg) ldrw(w, 19, CO(vi) + uint32_t(reg) * 4u); else movw(w, 31); }
    void address(int w) { e(0xD3400000u | 60u << 16 | 9u << 10 | uint32_t(w) << 5 | 9u); } // x9 = (w * 16) & 0x3FF0
    void address(int viReg, int32_t imm)
    {
        if (!viReg) { immw(9, (uint32_t(imm) * 16u) & 0x3FF0u); return; }
        vi(9, viReg);
        if (imm) addw(9, 9, imm);
        address(9);
    }
    void loadVf(const Pair &p)
    {
        if (p.ld == 32 || !p.lm) return;
        const int r = temp();
        rrr(0x3CE06800u, r, 26, 9);
        write(p.ld, r, p.lm, true, 0);
    }
    void storeLanes(int v, uint32_t m)
    {
        if (m == 15) { rrr(0x3CA06800u, v, 26, 9); return; }
        if (!m) return;
        rrr(0x8B000000u, 9, 26, 9);
        for (int i = 0; i < 4; ++i)
            if (m & (8 >> i))
            {
                int a = 9;
                if (i) { addx(11, 9, uint32_t(i) * 4u); a = 11; }
                if (i) e(0x0D008000u | uint32_t(i >> 1) << 30 | uint32_t(i & 1) << 12 | uint32_t(a) << 5 | uint32_t(v));
                else e(0xBD000000u | uint32_t(a) << 5 | uint32_t(v));
            }
    }

    void pushMacCode(int v, uint32_t m) // pushMac
    {
        ldrq(28, 19, CO(kW)); ldrq(29, 19, CO(kW) + 16);
        const int t = temp();
        e(0x4EA0D800u | uint32_t(v) << 5 | uint32_t(t)); // fcmeq #0
        rrr(0x4E201C00u, 28, 28, t);
        e(0x4EA0A800u | uint32_t(v) << 5 | uint32_t(t)); // cmlt #0
        rrr(0x4E201C00u, 29, 29, t);
        rrr(0x4EA01C00u, 28, 28, 29);
        e(0x4EB1B800u | 28 << 5 | 28);                   // addv
        e(0x1E260000u | 28 << 5 | 10);
        immw(11, m | m << 4); rrr(0x0A000000u, 10, 10, 11);
        ldrw(11, 19, CO(macN)); addw(11, 11, 1); strw(11, 19, CO(macN));
        e(0xD3400000u | 60u << 16 | 3u << 10 | 11 << 5 | 11); // ubfiz x11, x11, #4, #4
        rrr(0x8B000000u, 11, 11, 19);
        cycleTo(12); addx(12, 12, 4);
        static_assert(sizeof(Flag) == 16 && offsetof(Flag, v) == 8);
        strx(12, 11, CO(mac)); strw(10, 11, CO(mac) + 8u);
    }

    void upperOp(const Pair &p, uint32_t pc)
    {
        const int dst = p.toAcc ? ACC : p.ud;
        if (p.kind <= MSUB && p.kind >= ADD)
        {
            if ((dst == 32 && !p.macOn) || !p.um) return;
            const int a = operand(p.us, p.um);
            int b = -1, lane = -1;
            if (p.src < 4) { b = operand(p.ut, 8u >> p.src); lane = p.src; }
            else if (p.src == FULL) b = operand(p.ut, p.um);
            else if (p.src == SQ) { b = 8; lane = 0; }
            else { b = temp(); ldrs(b, 19, CO(i)); lane = 0; }
            const bool product = p.kind >= MUL;
            const int acc = p.kind >= MADD ? raw(ACC) : -1;
            const int r = temp();
            if (product)
            {
                if (lane >= 0) rrr(0x4F809000u | uint32_t(lane & 1) << 21 | uint32_t(lane >> 1) << 11, r, a, b);
                else rrr(0x6E20DC00u, r, a, b);
                if (p.kind == MADD) rrr(0x4E20D400u, r, acc, r);
                else if (p.kind == MSUB) rrr(0x4EA0D400u, r, acc, r);
            }
            else
            {
                int bb = b;
                if (lane >= 0) { dup(r, b, lane); bb = r; }
                rrr(p.kind == ADD ? 0x4E20D400u : 0x4EA0D400u, r, a, bb);
            }
            if (p.macOn) pushMacCode(r, p.um);
            // the accumulator is not limited when read, so a sum with it is only sure to be a number if it was one
            write(dst, r, p.um, true, p.kind < MADD || (clean[ACC] & p.um) == p.um ? 15 : 0);
            return;
        }
        if (p.kind == OMAX || p.kind == OMIN)
        {
            if (dst == 32 || !p.um) return;
            const int a = raw(p.us);
            int b;
            if (p.src == FULL) b = raw(p.ut);
            else
            {
                int s = 0, from;
                if (p.src == SI) { from = temp(); ldrs(from, 19, CO(i)); } else { from = raw(p.ut); s = p.src; }
                b = temp(); dup(b, from, s);
            }
            const int neg = 28, r = temp();
            rrr(0x4E201C00u, neg, a, b);
            e(0x4EA0A800u | uint32_t(neg) << 5 | uint32_t(neg));
            rrr(0x4EA06400u, r, a, b);  // smax
            rrr(0x4EA06C00u, 29, a, b); // smin
            if (p.kind == OMAX) { rrr(0x6E601C00u, neg, 29, r); } else rrr(0x6E601C00u, neg, r, 29);
            vmov(r, neg);
            const uint8_t cb = p.src == FULL ? clean[p.ut] : p.src == SI ? 15 : (clean[p.ut] & (8 >> p.src)) ? 15 : 0;
            write(dst, r, p.um, true, uint8_t(clean[p.us] & cb));
            return;
        }
        if (p.kind >= 10 && p.kind < 18)
        {
            static const int bits[4] = {0, 4, 12, 15};
            if (dst == 32 || !p.um) return;
            const int f = bits[(p.kind - 10) & 3];
            const bool toInt = p.kind >= 14;
            const int a = toInt ? operand(p.us, p.um) : raw(p.us), r = temp();
            if (f) e((toInt ? 0x4F00FC00u : 0x4F00E400u) | uint32_t(64 - f) << 16 | uint32_t(a) << 5 | uint32_t(r));
            else e((toInt ? 0x4EA1B800u : 0x4E21D800u) | uint32_t(a) << 5 | uint32_t(r));
            write(dst, r, p.um, true, toInt ? 0 : 15);
            return;
        }
        if (p.kind == 20)
        {
            if (dst == 32 || !p.um) return;
            const int a = operand(p.us, p.um), r = temp();
            e(0x4EA0F800u | uint32_t(a) << 5 | uint32_t(r));
            write(dst, r, p.um, true, 15);
            return;
        }
        if (p.up == unop) return;
        ++calls[p.up == uclip ? 1 : p.macOn ? 2 : 3];
        if (p.kind <= MSUB && p.src == SQ) strs(8, 19, CO(q));
        callHandler(p.up, pc, "up");
        if (p.wr[0].lanes) clean[p.wr[0].reg] = uint8_t((clean[p.wr[0].reg] & ~p.wr[0].lanes));
        if (p.toAcc) clean[ACC] = 0;
    }

    int kick = 0; // pairs until the XGKICK packet is sent

    void sendKickNow() { movx(0, 19); call(reinterpret_cast<const void *>(&sendKick)); ldrq(30, 19, CO(kS)); ldrq(31, 19, CO(kU)); forget(); }

    void lowerOp(const Pair &p, uint32_t pc, const Pair *before)
    {
        const Fn f = p.lo;
        if (f == lnop) return;
        auto branchValue = [&](int w, int reg) { if (before && readsOldVi(p, *before) && viSet(*before) == uint32_t(reg)) movw(w, 25); else vi(w, reg); };
        if (f == lq) { if (p.ld != 32) { address(p.is, p.imm); loadVf(p); } return; }
        if (f == sq) { const int v = raw(p.ls); address(p.it, p.imm); storeLanes(v, p.lm); return; }
        if (f == lqi || f == lqd || f == sqi || f == sqd)
        {
            const bool store = f == sqi || f == sqd, dec = f == lqd || f == sqd;
            const int reg = store ? p.it : p.is, v = store ? raw(p.ls) : -1;
            vi(10, reg);
            if (dec && reg) { addw(12, 10, -1); address(12); } else address(10);
            if (store) { movw(13, 10); storeLanes(v, p.lm); movw(10, 13); } else loadVf(p);
            if (reg) { addw(12, 10, dec ? -1 : 1); storeVi(reg, 12); }
            return;
        }
        if (f == ilw || f == ilwr)
        {
            if (p.id == 16) return;
            address(p.is, f == ilw ? p.imm : 0);
            const uint32_t lane = p.lm & 8 ? 0 : p.lm & 4 ? 4 : p.lm & 2 ? 8 : 12;
            if (lane) addx(9, 9, lane);
            rrr(0x78E06800u, 10, 26, 9);
            strw(10, 19, CO(vi) + p.id * 4u);
            return;
        }
        if (f == isw || f == iswr)
        {
            address(p.is, f == isw ? p.imm : 0);
            vi(10, p.it); uxth(10, 10);
            rrr(0x8B000000u, 9, 26, 9);
            for (uint32_t i = 0; i < 4; ++i) if (p.lm & (8u >> i)) strw(10, 9, i * 4u);
            return;
        }
        if (f == iaddi)
        {
            if (p.id == 16) return;
            vi(10, p.id);
            if (!p.is) immw(12, uint32_t(p.imm));
            else
            {
                vi(12, p.is);
                if (p.imm > 4095 || p.imm < -4095) { immw(11, uint32_t(p.imm)); rrr(0x0B000000u, 12, 12, 11); }
                else if (p.imm) addw(12, 12, p.imm);
            }
            storeVi(p.id, 12);
            return;
        }
        if (f == iadd || f == isub || f == iand_ || f == ior_)
        {
            if (p.id == 16) return;
            vi(10, p.id); vi(11, p.is); vi(12, p.it);
            rrr(f == iadd ? 0x0B000000u : f == isub ? 0x4B000000u : f == iand_ ? 0x0A000000u : 0x2A000000u, 12, 11, 12);
            storeVi(p.id, 12);
            return;
        }
        if (f == mtir) { if (p.id == 16) return; const int v = raw(p.ls); vi(10, p.id); umov(12, v, p.sel & 3); storeVi(p.id, 12); return; }
        if (f == mfir) { if (p.ld == 32 || !p.lm) return; const int r = temp(); vi(10, p.is); dupw(r, 10); write(p.ld, r, p.lm, true, 0); return; }
        if (f == move) { if (p.ld == 32 || !p.lm) return; const int v = raw(p.ls); write(p.ld, v, p.lm, false, clean[p.ls]); return; }
        if (f == mr32)
        {
            if (p.ld == 32 || !p.lm) return;
            const int v = raw(p.ls), r = temp();
            rrr(0x6E000000u | 4u << 11, r, v, v);
            write(p.ld, r, p.lm, true, uint8_t(((clean[p.ls] << 1) | (clean[p.ls] >> 3)) & 15));
            return;
        }
        if (f == xtop || f == xitop)
        {
            if (p.id == 16) return;
            ldrw(10, 19, f == xtop ? CO(top) : CO(itop));
            e(0x12002400u | 10 << 5 | 10); // and w10, w10, #0x3ff
            strw(10, 19, CO(vi) + p.id * 4u);
            return;
        }
        if (f == div_ || f == sqrt_)
        {
            const int d = operand(p.lt, 8u >> (p.sel >> 2));
            const int n = f == div_ ? operand(p.ls, 8u >> (p.sel & 3)) : -1;
            dups(29, d, p.sel >> 2);
            if (f == sqrt_) { e(0x1E20C000u | 29 << 5 | 29); e(0x1E21C000u | 29 << 5 | 9); }
            else
            {
                dups(28, n, p.sel & 3);
                e(0x1E202008u | 29 << 5);            // d == 0 ?
                e(0x1E201800u | 29 << 16 | 28 << 5 | 9); // q = n / d
                uint32_t *skip = out++;              // b.ne
                e(0x1E260000u | 28 << 5 | 10); e(0x1E260000u | 29 << 5 | 11);
                rrr(0x4A000000u, 10, 10, 11);        // signs differ ?
                e(0x12010000u | 10 << 5 | 10);       // and w10, w10, #0x80000000
                immw(11, 0x7F7FFFFFu);
                rrr(0x2A000000u, 10, 10, 11);
                e(0x1E270000u | 10 << 5 | 9);
                *skip = 0x54000000u | uint32_t(out - skip) << 5 | 1u;
            }
            addx(24, 20, uint32_t(now + 7));
            qState = Q_AT; qAt = now + 7;
            return;
        }
        if (f == xgkick)
        {
            if (kick) sendKickNow();
            vi(10, p.is); uxth(10, 10); strw(10, 19, CO(kickAddr));
            kick = 2;
            return;
        }
        if (f == b_) return;
        if (f == bal) { if (p.id != 16) { immw(10, uint32_t(p.imm)); strw(10, 19, CO(vi) + p.id * 4u); } return; }
        if (f == jr || f == jalr)
        {
            branchValue(27, p.is);
            e(0x12002800u | 27 << 5 | 27); // and w27, w27, #0x7ff
            if (f == jalr && p.id != 16) { immw(10, uint32_t(p.imm)); strw(10, 19, CO(vi) + p.id * 4u); }
            return;
        }
        if (f == ibeq || f == ibne)
        {
            branchValue(10, p.is); branchValue(11, p.it);
            e(0x6B00001Fu | 11 << 16 | 10 << 5);
            e(0x1A9F07E0u | (f == ibeq ? 1u : 0u) << 12 | 27);
            return;
        }
        if (f == ibltz || f == ibgtz || f == iblez || f == ibgez)
        {
            branchValue(10, p.is);
            e(0x7100001Fu | 10 << 5);
            const uint32_t inverse = f == ibltz ? 10u : f == ibgtz ? 13u : f == iblez ? 12u : 11u;
            e(0x1A9F07E0u | inverse << 12 | 27);
            return;
        }
        ++calls[f == rsqrt ? 4 : f == fmand ? 5 : f == fcand ? 6 : f == fcget ? 7 : f == mfp ? 8 : f == fcset ? 9 : (p.flags & F_EFU) ? 10 : 11];
        if (f == rsqrt) { strs(9, 19, CO(qNext)); strx(24, 19, CO(qReady)); }
        callHandler(f, pc, "lo");
        if (f == rsqrt) { ldrs(9, 19, CO(qNext)); ldrx(24, 19, CO(qReady)); qState = Q_UNKNOWN; }
        if (p.wr[1].lanes) clean[p.wr[1].reg] = uint8_t(clean[p.wr[1].reg] & ~p.wr[1].lanes);
    }

    static void efuWait(Ctx &c, uint32_t fl)
    {
        if ((fl & F_EFU) && c.efuReady > c.cyc) c.cyc = c.efuReady;
        if ((fl & F_WAITP) && c.pn && c.pReady[c.pn - 1] > c.cyc) c.cyc = c.pReady[c.pn - 1];
    }

    // Which of the last three pairs can matter to the code at pc (stalls of its first pairs, an old VI value)?
    static Key normal(const std::vector<Pair> &v, uint32_t pc, const uint16_t (&l)[3], bool kickPending)
    {
        Key k{uint16_t(pc), {kNone, kNone, kNone}, kickPending};
        bool need[3] = {};
        for (uint32_t m = 0; m < 3; ++m)
        {
            const Pair &p = v[(pc + m) & 0x7FF];
            for (uint32_t d = m + 1; d <= 3; ++d)
                if (l[d - m - 1] != kNone && waitsFor(p, v[l[d - m - 1]])) need[d - m - 1] = true;
            if (p.branch || (p.flags & (F_EBIT | F_BAD))) { for (uint32_t d = 0; d < 3 - m; ++d) need[d] = true; break; }
        }
        if (l[0] != kNone && readsOldVi(v[pc], v[l[0]])) need[0] = true;
        for (int i = 0; i < 3; ++i) if (need[i]) k.l[i] = l[i];
        return k;
    }

    struct Fixup { uint32_t *at; Key key; };
    std::vector<Fixup> fixups;
    std::vector<Key> queue;

    uint32_t keyIndex(const Key &k) { keys.push_back(k); return uint32_t(keys.size() - 1); }
    void leave(Exit why, uint32_t pc, const Key &k)
    {
        immw(9, pc); strw(9, 19, CO(pc));
        immw(9, keyIndex(k)); strw(9, 19, CO(exitKey));
        immw(0, why); b(exitCode);
    }
    void edge(Prog &g, const std::vector<Pair> &v, uint32_t pc, const uint16_t (&l)[3])
    {
        const Key k = normal(v, pc, l, kick != 0);
        auto it = g.blocks.find(k);
        if (it != g.blocks.end() && it->second) { b(it->second); return; }
        if (it == g.blocks.end()) { g.blocks[k] = nullptr; queue.push_back(k); }
        fixups.push_back({out, k});
        ++out;
    }

    void block(Prog &g, const std::vector<Pair> &v, const Key &key)
    {
        ++blocks;
        g.blocks[key] = out;
        forget();
        std::memset(clean, 0, sizeof(clean)); clean[0] = 15;
        now = 0; qState = Q_UNKNOWN; kick = key.kick ? 1 : 0;
        for (int i = 0; i < 3; ++i) { past[i] = Past{}; if (key.l[i] != kNone) past[i] = Past{key.l[i], false, 0, 21 + i}; }
        uint32_t pc = key.pc;
        int branchPc = -1;
        bool ending = false;
        for (uint32_t count = 0;; ++count)
        {
            const Pair &p = v[pc];
            const bool last = branchPc >= 0 || ending;
            const bool unusual = (p.flags & F_BAD) || (last && (p.branch || (p.flags & F_EBIT))) || (p.branch && (p.flags & F_EBIT));
            if (unusual)
            {
                // Only pairs outside a delay slot can be handed over (the state is complete there). A branch whose delay
                // slot is unusual was already handed over itself, see below.
                endTime(v, pc);
                Key k{uint16_t(pc), {past[0].pc, past[1].pc, past[2].pc}, kick != 0};
                leave(EX_BAD, pc, k);
                return;
            }
            if (!last && (p.branch || (p.flags & F_EBIT)))
            {
                const Pair &n = v[(pc + 1) & 0x7FF];
                if ((n.flags & (F_BAD | F_EBIT)) || n.branch)
                {
                    endTime(v, pc);
                    Key k{uint16_t(pc), {past[0].pc, past[1].pc, past[2].pc}, kick != 0};
                    leave(EX_BAD, pc, k);
                    return;
                }
            }
            if (count >= 400 && !last)
            {
                endTime(v, pc);
                const uint16_t l[3] = {past[0].pc, past[1].pc, past[2].pc};
                edge(g, v, pc, l);
                return;
            }

            // when does this pair issue ?
            int waits = 0;
            for (int d = 0; d < 3; ++d)
            {
                const Past &q = past[d];
                if (q.pc == kNone || !waitsFor(p, v[q.pc])) continue;
                if (q.rel) now = std::max(now, q.at + 4);
                else waits |= 1 << d;
            }
            const uint32_t fl = p.flags;
            const bool sync = (fl & F_SYNCQ) && qState != Q_DONE;
            if (sync && qState == Q_AT) { now = std::max(now, qAt); e(0x1E204000u | 9 << 5 | 8); qState = Q_DONE; }
            const bool dynQ = sync && qState == Q_UNKNOWN;
            if (waits || dynQ || (fl & (F_EFU | F_WAITP)))
            {
                cycleTo(9);
                for (int d = 0; d < 3; ++d) if (waits & (1 << d)) { addx(10, past[d].reg, 4); maxx(9, 9, 10); }
                if (dynQ) { maxx(9, 9, 24); e(0x1E204000u | 9 << 5 | 8); qState = Q_DONE; }
                keepPast();
                newBase(9);
                if (fl & (F_EFU | F_WAITP))
                {
                    strx(20, 19, CO(cyc)); movx(0, 19); immw(1, fl); call(reinterpret_cast<const void *>(&efuWait));
                    ldrx(20, 19, CO(cyc)); ldrq(30, 19, CO(kS)); ldrq(31, 19, CO(kU)); forget();
                }
            }
            if ((fl & F_READQ) && qState != Q_DONE)
            {
                if (qState == Q_AT) { if (qAt <= now) { e(0x1E204000u | 9 << 5 | 8); qState = Q_DONE; } }
                else
                {
                    cycleTo(9);
                    e(0xEB00001Fu | 9 << 16 | 24 << 5);            // cmp x24, x9
                    e(0x1E200C00u | 8 << 16 | 9u << 12 | 9 << 5 | 8); // fcsel s8, s9, s8, ls
                }
            }

            // the pair
            const Pair *before = past[0].pc != kNone ? &v[past[0].pc] : nullptr;
            unpin(); noInPlace = false;
            if (fl & F_LU) { lowerOp(p, pc, before); unpin(); upperOp(p, pc); }
            else if (fl & F_SHADOW)
            {
                // the lower half reads the register's old value; the upper half's result stays
                const int key0 = p.shadow;
                ldrq(28, 19, vfAt(key0)); strq(28, 19, CO(shadowOld));
                upperOp(p, pc); unpin();
                const uint8_t cleanNew = clean[key0];
                ldrq(28, 19, vfAt(key0)); strq(28, 19, CO(shadowNew));
                ldrq(28, 19, CO(shadowOld)); strq(28, 19, vfAt(key0));
                drop(key0); drop(key0 | CLAMP); clean[key0] = 0;
                lowerOp(p, pc, before); unpin();
                ldrq(28, 19, CO(shadowNew)); strq(28, 19, vfAt(key0));
                drop(key0); drop(key0 | CLAMP); clean[key0] = cleanNew;
            }
            else { upperOp(p, pc); unpin(); lowerOp(p, pc, before); }
            unpin();
            if (fl & F_IBIT) { immw(9, uint32_t(p.imm)); strw(9, 19, CO(i)); }

            past[2] = past[1]; past[1] = past[0]; past[0] = Past{uint16_t(pc), true, now, -1};
            ++now;
            if (kick && --kick == 0) sendKickNow();
            if (last)
            {
                const uint16_t l[3] = {past[0].pc, past[1].pc, past[2].pc};
                endTime(v, pc);
                if (ending)
                {
                    if (kick) { kick = 0; sendKickNow(); }
                    leave(EX_END, (pc + 1) & 0x7FF, Key{uint16_t((pc + 1) & 0x7FF), {kNone, kNone, kNone}, false});
                    return;
                }
                const Pair &br = v[uint32_t(branchPc)];
                uint32_t *notTaken = nullptr;
                if (br.branch == 1) notTaken = out++; // cbz w27
                // a taken branch: is the cycle budget used up ?
                ldrx(9, 19, CO(budget));
                e(0xEB00001Fu | 9 << 16 | 20 << 5);
                uint32_t *inBudget = out++; // b.ls
                if (br.branch == 3) strw(27, 19, CO(pc)); else { immw(9, br.target); strw(9, 19, CO(pc)); }
                if (kick) { sendKickNow(); }
                immw(0, EX_END); b(exitCode);
                *inBudget = 0x54000000u | uint32_t(out - inBudget) << 5 | 9u;
                if (br.branch == 3)
                {
                    strw(27, 19, CO(pc));
                    immw(9, keyIndex(Key{0, {l[0], l[1], l[2]}, kick != 0})); strw(9, 19, CO(exitKey));
                    immw(0, EX_JUMP); b(exitCode);
                    return;
                }
                edge(g, v, br.target, l);
                if (notTaken) { *notTaken = 0x34000000u | uint32_t(out - notTaken) << 5 | 27u; edge(g, v, (pc + 1) & 0x7FF, l); }
                return;
            }
            if (p.branch) branchPc = int(pc);
            if (fl & F_EBIT) ending = true;
            pc = (pc + 1) & 0x7FF;
        }
    }
    // the state between blocks: x20 = next free cycle, x21..x23 = cycles of the last three pairs
    void endTime(const std::vector<Pair> &, uint32_t)
    {
        for (int i = 0; i < 3; ++i)
        {
            const Past &q = past[i];
            if (q.pc == kNone) continue;
            if (!q.rel) movx(10 + i, q.reg);
            else if (q.at >= 0) addx(10 + i, 20, uint32_t(q.at));
            else e(0xD1000000u | uint32_t(-q.at) << 10 | 20 << 5 | uint32_t(10 + i));
        }
        for (int i = 0; i < 3; ++i) if (past[i].pc != kNone) { movx(21 + i, 10 + i); past[i].rel = false; past[i].reg = 21 + i; }
        if (now) addx(20, 20, uint32_t(now));
        now = 0;
        if (qState == Q_AT) qState = Q_UNKNOWN;
    }

    bool start()
    {
        if (base) return ok;
        base = static_cast<uint32_t *>(mmap(nullptr, kSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (base == MAP_FAILED) { base = reinterpret_cast<uint32_t *>(1); std::fprintf(stderr, "[vu1] no executable memory: generated code is off\n"); return ok = false; }
        reset();
        return ok = true;
    }
    uint32_t *firstBlock = nullptr;
    void reset()
    {
        out = base; keys.clear();
        // uint32_t enter(Ctx *, code)
        enterCode = out;
        e(0xA9B67BFDu);                                            // stp x29, x30, [sp, #-160]!
        for (int i = 0; i < 5; ++i) e(0xA9000000u | uint32_t(2 + i * 2) << 15 | uint32_t(20 + i * 2) << 10 | 31 << 5 | uint32_t(19 + i * 2)); // stp x19.., [sp, #16..]
        for (int i = 0; i < 4; ++i) e(0x6D000000u | uint32_t(12 + i * 2) << 15 | uint32_t(9 + i * 2) << 10 | 31 << 5 | uint32_t(8 + i * 2));   // stp d8..
        movx(19, 0);
        ldrx(20, 19, CO(cyc)); for (int i = 0; i < 3; ++i) ldrx(21 + i, 19, CO(h) + uint32_t(i) * 8u);
        ldrx(24, 19, CO(qReady)); ldrs(8, 19, CO(q)); ldrs(9, 19, CO(qNext)); ldrw(25, 19, CO(bkVal));
        ldrx(26, 19, CO(data)); ldrx(28, 19, CO(pairs)); ldrq(30, 19, CO(kS)); ldrq(31, 19, CO(kU));
        e(0xD61F0000u | 1 << 5);
        exitCode = out;
        strx(20, 19, CO(cyc)); for (int i = 0; i < 3; ++i) strx(21 + i, 19, CO(h) + uint32_t(i) * 8u);
        strx(24, 19, CO(qReady)); strs(8, 19, CO(q)); strs(9, 19, CO(qNext)); strw(25, 19, CO(bkVal));
        for (int i = 0; i < 5; ++i) e(0xA9400000u | uint32_t(2 + i * 2) << 15 | uint32_t(20 + i * 2) << 10 | 31 << 5 | uint32_t(19 + i * 2));
        for (int i = 0; i < 4; ++i) e(0x6D400000u | uint32_t(12 + i * 2) << 15 | uint32_t(9 + i * 2) << 10 | 31 << 5 | uint32_t(8 + i * 2));
        e(0xA8CA7BFDu);                                            // ldp x29, x30, [sp], #160
        e(0xD65F03C0u);
        firstBlock = out;
        __builtin___clear_cache(reinterpret_cast<char *>(base), reinterpret_cast<char *>(out));
    }
    bool full() const { return size_t(out - base) * 4u > kSize - (4u << 20); }

    uint32_t *code(Prog &g, const std::vector<Pair> &v, const Key &want)
    {
        auto it = g.blocks.find(want);
        if (it != g.blocks.end()) return it->second;
        uint32_t *from = out;
        queue.clear(); fixups.clear();
        queue.push_back(want);
        while (!queue.empty())
        {
            const Key k = queue.back();
            queue.pop_back();
            block(g, v, k);
        }
        for (const Fixup &f : fixups) branchTo(f.at, g.blocks[f.key]);
        __builtin___clear_cache(reinterpret_cast<char *>(from), reinterpret_cast<char *>(out));
        return g.blocks[want];
    }
#undef CO
};
