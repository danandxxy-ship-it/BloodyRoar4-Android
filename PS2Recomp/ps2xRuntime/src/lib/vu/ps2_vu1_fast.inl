// VU1 for arm64 phones, included at the end of ps2_vu1_core.cpp. Same programs, same results as VU1Interpreter::run, but
// each 16 KB code image is decoded once into handlers and the pipeline is worked out ahead of time:
//  - FMAC / load results are interlocked on the console, so they are written at once and only the stall is counted
//    (Pair::dep: which of the 3 previous pairs this one waits for);
//  - what a program can see early or late keeps its cycle: Q, P, the MAC and clip flags, branches reading an old VI;
//  - MAC flags are computed only where some later instruction can read them.
// Arithmetic is NEON with the VU's own rules: round to zero, denormals are zero, no infinities (ARM's round-to-zero
// overflow already gives the largest float). Programs using the status flags or stopping by the D / T bits go to the
// interpreter. XGKICK sends the packet after the next pair. PS2X_VU_SLOW=1 turns this off.

#include <arm_neon.h>
#include <memory>
#include <vector>

#pragma clang fp contract(off)

namespace vufast
{
    struct Ctx;
    struct Pair;
    using Fn = void (*)(Ctx &, const Pair &);

    enum : uint16_t
    {
        F_READQ = 1, F_SYNCQ = 2, F_EFU = 4, F_WAITP = 8, F_LU = 16, F_SHADOW = 32, F_IBIT = 64, F_EBIT = 128, F_BAD = 256,
        F_SPECIAL = F_IBIT | F_EBIT | F_LU | F_SHADOW | F_BAD, F_WAIT = F_READQ | F_SYNCQ | F_EFU | F_WAITP
    };

    struct Acc { uint8_t reg, lanes; };

    struct Pair
    {
        Fn up, lo;
        uint8_t us, ut, ud, um;      // upper: source registers, destination, lane mask
        uint8_t ls, lt, ld, lm;      // lower VF fields
        uint8_t is, it, id, sel;     // lower VI fields (destinations redirected when 0), fsf | ftf << 2
        int32_t imm;
        uint16_t flags;
        uint8_t dep;                 // bit n: stalls on the pair n + 1 before it
        uint8_t shadow;              // F_SHADOW: the upper's destination register
        // for the pairs after a taken branch, whose predecessors are only known at run time
        Acc rd[4], wr[2];
        uint16_t viRead, viLate;     // VI read; VI written with a load's latency
        // control flow, for the flag analysis
        uint8_t branch;              // 0 no, 1 conditional, 2 always, 3 to a register
        bool macWrite, macRead;
        uint16_t target;
        // what the upper half is, for the code generator: Op, 10..17 ITOF/FTOI, 20 ABS, else 99 (use the handler)
        uint8_t kind, src;
        bool toAcc, macOn;
    };

    struct Prog
    {
        uint64_t hash = 0;
        uint64_t used = 0;
        std::vector<uint8_t> code;
        std::vector<Pair> pairs;
        std::shared_ptr<void> jit; // Jit::Prog
    };

    struct Flag { uint64_t ready; uint32_t v; };

    struct alignas(64) Ctx
    {
        float32x4_t vf[33]; // 32: where writes to VF00 go
        float32x4_t acc;
        int32_t vi[17];     // 16: where writes to VI00 go
        float q, p, i;
        uint32_t r;
        uint64_t cyc, prev; // issue cycle of this pair and of the one before
        uint8_t *data;
        uint32_t ctl;       // non-zero: some countdown below is running
        uint32_t branchIn, endIn, kickIn;
        uint32_t target, kickAddr, pc;
        float qNext; uint64_t qReady; bool qPend;
        float pv[2]; uint64_t pReady[2]; uint32_t pn; uint64_t efuReady;
        Flag mac[16]; uint32_t macN;
        Flag clip[16]; uint32_t clipN, clipWork;
        int32_t bkVal; uint32_t bkReg; uint64_t bkCyc;
        uint32_t top, itop;
        GS *gs; PS2Memory *mem;
        uint64_t fpcr;
        // generated code
        uint32x4_t kS, kU, shadowOld, shadowNew, kW[2];
        uint64_t h[3], budget;
        const Pair *pairs;
        uint32_t exitKey;
    };

    alignas(16) static const uint32_t kMask[16][4] = {
#define M(n) {(n) & 8 ? ~0u : 0u, (n) & 4 ? ~0u : 0u, (n) & 2 ? ~0u : 0u, (n) & 1 ? ~0u : 0u}
        M(0), M(1), M(2), M(3), M(4), M(5), M(6), M(7), M(8), M(9), M(10), M(11), M(12), M(13), M(14), M(15)
#undef M
    };

    static inline uint64_t getFpcr() { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
    static inline void setFpcr(uint64_t v) { __asm__ volatile("msr fpcr, %0" : : "r"(v)); }
    static inline uint64_t vuFpcr(uint64_t v) { return v | (3ull << 22) | (1ull << 24); } // round to zero, flush to zero

    // infinities and NaNs are just large numbers on the VU
    static inline float32x4_t opnd(float32x4_t v)
    {
        const int32x4_t a = vminq_s32(vreinterpretq_s32_f32(v), vdupq_n_s32(0x7F7FFFFF));
        return vreinterpretq_f32_u32(vminq_u32(vreinterpretq_u32_s32(a), vdupq_n_u32(0xFF7FFFFFu)));
    }
    static inline float opnd1(float v)
    {
        uint32_t b; std::memcpy(&b, &v, 4);
        if ((b & 0x7F800000u) == 0x7F800000u) b = (b & 0x80000000u) | 0x7F7FFFFFu;
        else if (!(b & 0x7F800000u)) b &= 0x80000000u;
        std::memcpy(&v, &b, 4);
        return v;
    }
    static inline float lane(const Ctx &c, uint32_t reg, uint32_t l) { float f[4]; vst1q_f32(f, c.vf[reg]); return opnd1(f[l]); }
    static inline uint32_t laneBits(const Ctx &c, uint32_t reg, uint32_t l) { uint32_t f[4]; vst1q_u32(f, vreinterpretq_u32_f32(c.vf[reg])); return f[l]; }
    static inline void put(float32x4_t &d, float32x4_t v, uint32_t m)
    {
        d = m == 15 ? v : vbslq_f32(vld1q_u32(kMask[m]), v, d);
    }

    // ---- upper --------------------------------------------------------------------------------------------------------
    enum Op { ADD, SUB, MUL, MADD, MSUB, OMAX, OMIN };
    enum Src { X, Y, Z, W, FULL, SQ, SI };

    template <int S> static inline float32x4_t second(const Ctx &c, const Pair &p)
    {
        if constexpr (S == FULL) return opnd(c.vf[p.ut]);
        else if constexpr (S == SQ) return vdupq_n_f32(c.q);
        else if constexpr (S == SI) return vdupq_n_f32(c.i);
        else return opnd(vdupq_laneq_f32(c.vf[p.ut], S));
    }

    static inline void pushMac(Ctx &c, float32x4_t v, uint32_t m)
    {
        static const uint32_t w[4] = {8, 4, 2, 1};
        const uint32x4_t weight = vld1q_u32(w);
        const uint32_t z = vaddvq_u32(vandq_u32(vceqzq_f32(v), weight));
        const uint32_t s = vaddvq_u32(vandq_u32(vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_f32(v), 31)), weight));
        c.mac[++c.macN & 15] = Flag{c.cyc + 4, (z & m) | (s & m) << 4};
    }

    template <int O, int S, bool TOACC, bool MAC> static void fmac(Ctx &c, const Pair &p)
    {
        const float32x4_t a = opnd(c.vf[p.us]), b = second<S>(c, p);
        float32x4_t v;
        if constexpr (O == ADD) v = vaddq_f32(a, b);
        else if constexpr (O == SUB) v = vsubq_f32(a, b);
        else if constexpr (O == MUL) v = vmulq_f32(a, b);
        else if constexpr (O == MADD) v = vaddq_f32(c.acc, vmulq_f32(a, b));
        else v = vsubq_f32(c.acc, vmulq_f32(a, b));
        if constexpr (MAC) pushMac(c, v, p.um);
        put(TOACC ? c.acc : c.vf[p.ud], v, p.um);
    }

    // --
    template <bool TOACC, bool MAC> static void outer(Ctx &c, const Pair &p) // OPMULA, OPMSUB
    {
        const float32x4_t a = opnd(c.vf[p.us]), b = opnd(c.vf[p.ut]);
        const float32x4_t ay = vextq_f32(a, a, 1), bz = vextq_f32(b, b, 2); // a: y z w x ; b: z w x y
        float32x4_t l = vsetq_lane_f32(vgetq_lane_f32(a, 0), ay, 2);         // y z x
        float32x4_t r = vsetq_lane_f32(vgetq_lane_f32(b, 1), vsetq_lane_f32(vgetq_lane_f32(b, 0), bz, 1), 2); // z x y
        float32x4_t v = vmulq_f32(l, r);
        if constexpr (!TOACC) v = vsubq_f32(c.acc, v);
        v = vsetq_lane_f32(0.0f, v, 3);
        if constexpr (MAC) pushMac(c, v, p.um);
        put(TOACC ? c.acc : c.vf[p.ud], v, p.um);
    }

    // MAX / MINI compare the bits, as the VU does: no denormal or infinity handling
    template <bool MAXIMUM, int S> static void minmax(Ctx &c, const Pair &p)
    {
        const int32x4_t a = vreinterpretq_s32_f32(c.vf[p.us]);
        int32x4_t b;
        if constexpr (S == FULL) b = vreinterpretq_s32_f32(c.vf[p.ut]);
        else if constexpr (S == SI) b = vreinterpretq_s32_f32(vdupq_n_f32(c.i));
        else b = vreinterpretq_s32_f32(vdupq_laneq_f32(c.vf[p.ut], S));
        const uint32x4_t bothNeg = vcltzq_s32(vandq_s32(a, b));
        const int32x4_t hi = vmaxq_s32(a, b), lo = vminq_s32(a, b);
        put(c.vf[p.ud], vreinterpretq_f32_s32(MAXIMUM ? vbslq_s32(bothNeg, lo, hi) : vbslq_s32(bothNeg, hi, lo)), p.um);
    }

    template <int SH> static void itof(Ctx &c, const Pair &p)
    {
        const int32x4_t a = vreinterpretq_s32_f32(c.vf[p.us]);
        float32x4_t v;
        if constexpr (SH == 0) v = vcvtq_f32_s32(a); else v = vcvtq_n_f32_s32(a, SH);
        put(c.vf[p.ud], v, p.um);
    }
    template <int SH> static void ftoi(Ctx &c, const Pair &p)
    {
        const float32x4_t a = opnd(c.vf[p.us]);
        int32x4_t v;
        if constexpr (SH == 0) v = vcvtq_s32_f32(a); else v = vcvtq_n_s32_f32(a, SH);
        put(c.vf[p.ud], vreinterpretq_f32_s32(v), p.um);
    }
    static void uabs(Ctx &c, const Pair &p) { put(c.vf[p.ud], vabsq_f32(opnd(c.vf[p.us])), p.um); }
    static void unop(Ctx &, const Pair &) {}
    static void uclip(Ctx &c, const Pair &p)
    {
        const uint32_t wb = laneBits(c, p.ut, 3);
        const int32_t limit = (wb & 0x7F800000u) ? int32_t(wb & 0x7FFFFFFFu) : 0x007FFFFF;
        uint32_t b[4]; vst1q_u32(b, vreinterpretq_u32_f32(c.vf[p.us]));
        uint32_t f = 0;
        for (int k = 0; k < 3; ++k) { f |= uint32_t(int32_t(b[k]) > limit) << (2 * k); f |= uint32_t(int32_t(b[k] ^ 0x80000000u) > limit) << (2 * k + 1); }
        c.clipWork = (c.clipWork << 6 | f) & 0xFFFFFFu;
        c.clip[++c.clipN & 15] = Flag{c.cyc + 4, c.clipWork};
    }

    // ---- lower --------------------------------------------------------------------------------------------------------
    static inline uint8_t *at(Ctx &c, int32_t qw) { return c.data + ((uint32_t(qw) * 16u) & 0x3FFFu); }
    static inline float32x4_t load(Ctx &c, int32_t qw) { return vld1q_f32(reinterpret_cast<const float *>(at(c, qw))); }
    static inline void store(Ctx &c, int32_t qw, float32x4_t v, uint32_t m)
    {
        float *a = reinterpret_cast<float *>(at(c, qw));
        vst1q_f32(a, m == 15 ? v : vbslq_f32(vld1q_u32(kMask[m]), v, vld1q_f32(a)));
    }
    static inline uint32_t visible(const Flag *f, uint32_t n, uint64_t cyc)
    {
        for (uint32_t k = 0; k < 15; ++k) if (f[(n - k) & 15].ready <= cyc) return f[(n - k) & 15].v;
        return f[(n - 15) & 15].v;
    }
    // an integer result a branch in the very next pair does not see yet
    static inline void setVi(Ctx &c, uint32_t reg, int32_t v) { c.bkVal = c.vi[reg]; c.bkReg = reg; c.bkCyc = c.cyc; c.vi[reg] = int16_t(v); }
    static inline int32_t branchVi(const Ctx &c, uint32_t reg) { return int16_t(c.bkReg == reg && c.bkCyc == c.prev ? c.bkVal : c.vi[reg]); }
    static inline void go(Ctx &c, uint32_t target) { c.target = target; c.branchIn = 2; c.ctl |= 1; }

    static void lnop(Ctx &, const Pair &) {}
    static void lq(Ctx &c, const Pair &p) { put(c.vf[p.ld], load(c, c.vi[p.is] + p.imm), p.lm); }
    static void sq(Ctx &c, const Pair &p) { store(c, c.vi[p.it] + p.imm, c.vf[p.ls], p.lm); }
    static inline int32_t word(Ctx &c, int32_t qw, uint32_t m) { int16_t v; std::memcpy(&v, at(c, qw) + (m & 8 ? 0 : m & 4 ? 4 : m & 2 ? 8 : 12), 2); return v; }
    static void ilw(Ctx &c, const Pair &p) { c.vi[p.id] = word(c, c.vi[p.is] + p.imm, p.lm); }
    static void isw(Ctx &c, const Pair &p) { store(c, c.vi[p.is] + p.imm, vreinterpretq_f32_u32(vdupq_n_u32(uint16_t(c.vi[p.it]))), p.lm); }
    static void ilwr(Ctx &c, const Pair &p) { c.vi[p.id] = word(c, uint16_t(c.vi[p.is]), p.lm); }
    static void iswr(Ctx &c, const Pair &p) { store(c, uint16_t(c.vi[p.is]), vreinterpretq_f32_u32(vdupq_n_u32(uint16_t(c.vi[p.it]))), p.lm); }
    static void lqi(Ctx &c, const Pair &p) { const int32_t a = c.vi[p.is]; put(c.vf[p.ld], load(c, uint16_t(a)), p.lm); if (p.is) setVi(c, p.is, a + 1); }
    static void lqd(Ctx &c, const Pair &p) { if (p.is) setVi(c, p.is, c.vi[p.is] - 1); put(c.vf[p.ld], load(c, uint16_t(c.vi[p.is])), p.lm); }
    static void sqi(Ctx &c, const Pair &p) { const int32_t a = c.vi[p.it]; store(c, uint16_t(a), c.vf[p.ls], p.lm); if (p.it) setVi(c, p.it, a + 1); }
    static void sqd(Ctx &c, const Pair &p) { if (p.it) setVi(c, p.it, c.vi[p.it] - 1); store(c, uint16_t(c.vi[p.it]), c.vf[p.ls], p.lm); }
    static void iaddi(Ctx &c, const Pair &p) { setVi(c, p.id, c.vi[p.is] + p.imm); } // IADDIU, ISUBIU, IADDI
    static void iadd(Ctx &c, const Pair &p) { setVi(c, p.id, c.vi[p.is] + c.vi[p.it]); }
    static void isub(Ctx &c, const Pair &p) { setVi(c, p.id, c.vi[p.is] - c.vi[p.it]); }
    static void iand_(Ctx &c, const Pair &p) { setVi(c, p.id, c.vi[p.is] & c.vi[p.it]); }
    static void ior_(Ctx &c, const Pair &p) { setVi(c, p.id, c.vi[p.is] | c.vi[p.it]); }
    static void mtir(Ctx &c, const Pair &p) { setVi(c, p.id, int32_t(laneBits(c, p.ls, p.sel & 3))); }
    static void mfir(Ctx &c, const Pair &p) { put(c.vf[p.ld], vreinterpretq_f32_s32(vdupq_n_s32(int16_t(c.vi[p.is]))), p.lm); }
    static void move(Ctx &c, const Pair &p) { put(c.vf[p.ld], c.vf[p.ls], p.lm); }
    static void mr32(Ctx &c, const Pair &p) { put(c.vf[p.ld], vextq_f32(c.vf[p.ls], c.vf[p.ls], 1), p.lm); }
    static void fceq(Ctx &c, const Pair &p) { c.vi[1] = visible(c.clip, c.clipN, c.cyc) == uint32_t(p.imm); }
    static void fcand(Ctx &c, const Pair &p) { c.vi[1] = (visible(c.clip, c.clipN, c.cyc) & uint32_t(p.imm)) != 0; }
    static void fcor(Ctx &c, const Pair &p) { c.vi[1] = (visible(c.clip, c.clipN, c.cyc) | uint32_t(p.imm)) == 0xFFFFFFu; }
    static void fcget(Ctx &c, const Pair &p) { c.vi[p.id] = int32_t(visible(c.clip, c.clipN, c.cyc) & 0xFFFu); }
    static void fcset(Ctx &c, const Pair &p)
    {
        c.clipWork = uint32_t(p.imm);
        c.clip[++c.clipN & 15] = Flag{c.cyc + 4, c.clipWork};
    }
    static void fmeq(Ctx &c, const Pair &p) { c.vi[p.id] = visible(c.mac, c.macN, c.cyc) == uint16_t(c.vi[p.is]); }
    static void fmand(Ctx &c, const Pair &p) { c.vi[p.id] = int16_t(visible(c.mac, c.macN, c.cyc) & uint16_t(c.vi[p.is])); }
    static void fmor(Ctx &c, const Pair &p) { c.vi[p.id] = int16_t(visible(c.mac, c.macN, c.cyc) | uint16_t(c.vi[p.is])); }
    static void b_(Ctx &c, const Pair &p) { go(c, p.target); }
    static void bal(Ctx &c, const Pair &p) { c.vi[p.id] = p.imm; go(c, p.target); }
    static void jr(Ctx &c, const Pair &p) { go(c, uint16_t(branchVi(c, p.is)) & 0x7FFu); }
    static void jalr(Ctx &c, const Pair &p) { const uint32_t t = uint16_t(branchVi(c, p.is)) & 0x7FFu; c.vi[p.id] = p.imm; go(c, t); }
    static void ibeq(Ctx &c, const Pair &p) { if (branchVi(c, p.is) == branchVi(c, p.it)) go(c, p.target); }
    static void ibne(Ctx &c, const Pair &p) { if (branchVi(c, p.is) != branchVi(c, p.it)) go(c, p.target); }
    static void ibltz(Ctx &c, const Pair &p) { if (branchVi(c, p.is) < 0) go(c, p.target); }
    static void ibgtz(Ctx &c, const Pair &p) { if (branchVi(c, p.is) > 0) go(c, p.target); }
    static void iblez(Ctx &c, const Pair &p) { if (branchVi(c, p.is) <= 0) go(c, p.target); }
    static void ibgez(Ctx &c, const Pair &p) { if (branchVi(c, p.is) >= 0) go(c, p.target); }

    static inline void setQ(Ctx &c, float v, uint32_t lat) { c.qNext = v; c.qReady = c.cyc + lat; c.qPend = true; }
    static inline float big(bool neg) { return neg ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max(); }
    static void div_(Ctx &c, const Pair &p)
    {
        const float n = lane(c, p.ls, p.sel & 3), d = lane(c, p.lt, p.sel >> 2);
        setQ(c, d == 0.0f ? big(std::signbit(n) != std::signbit(d)) : n / d, 7);
    }
    static void sqrt_(Ctx &c, const Pair &p) { setQ(c, std::sqrt(std::fabs(lane(c, p.lt, p.sel >> 2))), 7); }
    static void rsqrt(Ctx &c, const Pair &p)
    {
        const float n = lane(c, p.ls, p.sel & 3), d = std::sqrt(std::fabs(lane(c, p.lt, p.sel >> 2)));
        setQ(c, d == 0.0f ? big(std::signbit(n)) : n / d, 13);
    }
    static void commitP(Ctx &c)
    {
        while (c.pn && c.pReady[0] <= c.cyc) { c.p = c.pv[0]; c.pv[0] = c.pv[1]; c.pReady[0] = c.pReady[1]; --c.pn; }
    }
    static void setP(Ctx &c, float v, uint32_t lat)
    {
        commitP(c);
        if (c.pn == 2) { c.pv[0] = c.pv[1]; c.pReady[0] = c.pReady[1]; c.pn = 1; }
        c.pv[c.pn] = opnd1(v); c.pReady[c.pn++] = c.cyc + lat; c.efuReady = c.cyc + lat - 1;
    }
    static void mfp(Ctx &c, const Pair &p) { commitP(c); put(c.vf[p.ld], vdupq_n_f32(c.p), p.lm); }
    static float poly(float s, const float *k, int n) { float v = k[n]; for (int i = n - 1; i >= 0; --i) v = k[i] + s * v; return v; }
    static float eatan(float v)
    {
        static const float k[] = {0.999999344348907f, -0.333298563957214f, 0.199465364217758f, -0.13085337519646f, 0.096420042216778f,
                                  -0.055909886956215f, 0.021861229091883f, -0.004054057877511f};
        return 0.785398185253143f + v * poly(v * v, k, 7);
    }
    static float sum3(const Ctx &c, const Pair &p) { const float x = lane(c, p.ls, 0), y = lane(c, p.ls, 1), z = lane(c, p.ls, 2); return x * x + y * y + z * z; }
    static float inv(float v) { return v != 0.0f ? 1.0f / v : v; }
    static void esadd(Ctx &c, const Pair &p) { setP(c, sum3(c, p), 11); }
    static void ersadd(Ctx &c, const Pair &p) { setP(c, inv(sum3(c, p)), 18); }
    static void eleng(Ctx &c, const Pair &p) { setP(c, std::sqrt(sum3(c, p)), 18); }
    static void erleng(Ctx &c, const Pair &p) { setP(c, inv(std::sqrt(sum3(c, p))), 24); }
    static void eatanxy(Ctx &c, const Pair &p) { const float x = lane(c, p.ls, 0); setP(c, x != 0.0f ? eatan(lane(c, p.ls, 1) / x) : 0.0f, 54); }
    static void eatanxz(Ctx &c, const Pair &p) { const float x = lane(c, p.ls, 0); setP(c, x != 0.0f ? eatan(lane(c, p.ls, 2) / x) : 0.0f, 54); }
    static void esum(Ctx &c, const Pair &p) { setP(c, lane(c, p.ls, 0) + lane(c, p.ls, 1) + lane(c, p.ls, 2) + lane(c, p.ls, 3), 12); }
    static void ersqrt(Ctx &c, const Pair &p) { const float v = lane(c, p.ls, p.sel & 3); setP(c, v >= 0.0f ? inv(std::sqrt(v)) : v, 18); }
    static void esqrt(Ctx &c, const Pair &p) { const float v = lane(c, p.ls, p.sel & 3); setP(c, v >= 0.0f ? std::sqrt(v) : v, 12); }
    static void esin(Ctx &c, const Pair &p)
    {
        static const float k[] = {1.0f, -0.166666567325592f, 0.008333025500178f, -0.000198074136279f, 0.000002601886990f};
        const float v = lane(c, p.ls, p.sel & 3);
        setP(c, v * poly(v * v, k, 4), 29);
    }
    static void ercpr(Ctx &c, const Pair &p) { setP(c, inv(lane(c, p.ls, p.sel & 3)), 12); }
    static void eatan_(Ctx &c, const Pair &p) { setP(c, eatan(lane(c, p.ls, p.sel & 3)), 54); }
    static void eexp(Ctx &c, const Pair &p)
    {
        static const float k[] = {0.249998688697815f, 0.031257584691048f, 0.002591371303424f, 0.000171562001924f, 0.000005430199963f, 0.000000690600018f};
        const float v = lane(c, p.ls, p.sel & 3);
        float e = 1.0f + v * poly(v, k, 5);
        e *= e; e *= e;
        setP(c, e != 0.0f ? 1.0f / e : big(false), 44);
    }
    static inline void spread(Ctx &c, const Pair &p) { put(c.vf[p.ld], vreinterpretq_f32_u32(vdupq_n_u32(c.r)), p.lm); }
    static void rnext(Ctx &c, const Pair &p)
    {
        c.r = (((c.r << 1) ^ ((c.r >> 4) & 1u) ^ ((c.r >> 22) & 1u)) & 0x7FFFFFu) | 0x3F800000u;
        spread(c, p);
    }
    static void rget(Ctx &c, const Pair &p) { spread(c, p); }
    static void rinit(Ctx &c, const Pair &p) { c.r = 0x3F800000u | (laneBits(c, p.ls, p.sel & 3) & 0x7FFFFFu); }
    static void rxor(Ctx &c, const Pair &p) { c.r = 0x3F800000u | ((c.r ^ laneBits(c, p.ls, p.sel & 3)) & 0x7FFFFFu); }
    static void xtop(Ctx &c, const Pair &p) { c.vi[p.id] = int32_t(c.top & 0x3FFu); }
    static void xitop(Ctx &c, const Pair &p) { c.vi[p.id] = int32_t(c.itop & 0x3FFu); }

    static void sendKick(Ctx &c)
    {
        c.kickIn = 0;
        const uint32_t from = (c.kickAddr * 16u) & 0x3FFFu;
        uint32_t size = 0;
        for (;;)
        {
            uint64_t tag; std::memcpy(&tag, c.data + ((from + size) & 0x3FFFu), 8);
            const uint32_t nloop = tag & 0x7FFFu, fmt = (tag >> 58) & 3u, nreg = ((tag >> 60) & 15u) ? (tag >> 60) & 15u : 16u;
            const uint64_t body = fmt == 0 ? uint64_t(nloop) * nreg * 16u : fmt == 1 ? ((uint64_t(nloop) * nreg + 1u) & ~1ull) * 8u : uint64_t(nloop) * 16u;
            if (size + 16u + body > 0x10000u) return; // runaway packet
            size += 16u + uint32_t(body);
            if (tag >> 15 & 1) break;
        }
        const uint8_t *src = c.data + from;
        static thread_local std::vector<uint8_t> wrapped;
        if (from + size > 0x4000u)
        {
            wrapped.resize(size);
            for (uint32_t o = 0; o < size; o += 16) std::memcpy(&wrapped[o], c.data + ((from + o) & 0x3FFFu), 16);
            src = wrapped.data();
        }
        setFpcr(c.fpcr);
        if (c.mem) c.mem->submitGifPacket(GifPathId::Path1, src, size);
        else c.gs->processGIFPacket(src, size);
        setFpcr(vuFpcr(c.fpcr));
    }
    static void xgkick(Ctx &c, const Pair &p)
    {
        if (c.kickIn) sendKick(c);
        c.kickAddr = uint16_t(c.vi[p.is]); c.kickIn = 2; c.ctl |= 4;
    }

    // ---- decoding ------------------------------------------------------------------------------------------------------
    static void rd(Pair &p, int half, uint8_t reg, uint8_t lanes)
    {
        if (!reg || !lanes) return;
        Acc *a = p.rd + half * 2;
        if (a[0].lanes && a[0].reg != reg) ++a;
        a->reg = reg; a->lanes |= lanes;
    }

    template <int O, bool TOACC> static Fn pickFmac(int s, bool mac)
    {
        static const Fn t[7][2] = {
#define R(S) {fmac<O, S, TOACC, false>, fmac<O, S, TOACC, true>}
            R(X), R(Y), R(Z), R(W), R(FULL), R(SQ), R(SI)
#undef R
        };
        return t[s][mac];
    }
    static Fn pick(int op, int s, bool toAcc, bool mac)
    {
        switch (op)
        {
        case ADD: return toAcc ? pickFmac<ADD, true>(s, mac) : pickFmac<ADD, false>(s, mac);
        case SUB: return toAcc ? pickFmac<SUB, true>(s, mac) : pickFmac<SUB, false>(s, mac);
        case MUL: return toAcc ? pickFmac<MUL, true>(s, mac) : pickFmac<MUL, false>(s, mac);
        case MADD: return toAcc ? pickFmac<MADD, true>(s, mac) : pickFmac<MADD, false>(s, mac);
        default: return toAcc ? pickFmac<MSUB, true>(s, mac) : pickFmac<MSUB, false>(s, mac);
        }
    }

    static void upper(Pair &p, uint32_t u, bool mac)
    {
        const uint8_t lanes = uint8_t(u >> 21 & 15), ft = uint8_t(u >> 16 & 31), fs = uint8_t(u >> 11 & 31), fd = uint8_t(u >> 6 & 31);
        const uint32_t op = u & 63;
        p.um = lanes; p.us = fs; p.ut = ft; p.ud = fd ? fd : 32;
        p.macWrite = false; p.kind = 99; p.macOn = mac;
        static const uint8_t bc[4] = {8, 4, 2, 1};
        int kind = -1, src = 0;
        bool toAcc = false;
        if (op < 0x30)
        {
            if (op == 0x2E) { p.up = mac ? outer<false, true> : outer<false, false>; rd(p, 0, fs, 14); rd(p, 0, ft, 14); p.macWrite = lanes; }
            else if (op < 0x10 || (op >= 0x18 && op < 0x1C)) { static const int8_t k[7] = {ADD, SUB, MADD, MSUB, 0, 0, MUL}; kind = k[op >> 2]; src = op & 3; }
            else if ((op >= 0x10 && op < 0x18) || op == 0x1D || op == 0x1F || op == 0x2B || op == 0x2F)
            {
                static const Fn mx[7] = {minmax<true, X>, minmax<true, Y>, minmax<true, Z>, minmax<true, W>, minmax<true, FULL>, nullptr, minmax<true, SI>};
                static const Fn mn[7] = {minmax<false, X>, minmax<false, Y>, minmax<false, Z>, minmax<false, W>, minmax<false, FULL>, nullptr, minmax<false, SI>};
                const bool isMax = op < 0x14 || op == 0x1D || op == 0x2B;
                src = op < 0x18 ? int(op & 3) : op >= 0x28 ? FULL : SI;
                p.up = (isMax ? mx : mn)[src];
                p.kind = isMax ? OMAX : OMIN; p.src = uint8_t(src);
                rd(p, 0, fs, lanes);
                if (src < 4) rd(p, 0, ft, bc[src]); else if (src == FULL) rd(p, 0, ft, lanes);
            }
            else if (op == 0x1C || op == 0x1E) { kind = MUL; src = op == 0x1C ? SQ : SI; }
            else if (op < 0x28) { static const int8_t k[4] = {ADD, MADD, SUB, MSUB}; kind = k[(op & 4) >> 1 | (op & 1)]; src = op & 2 ? SI : SQ; }
            else { static const int8_t k[6] = {ADD, MADD, MUL, -1, SUB, MSUB}; kind = k[op - 0x28]; src = FULL; }
            if (lanes && fd) p.wr[0] = {fd, lanes};
        }
        else if (op >= 0x3C)
        {
            const uint32_t s = (u & 3) | (u >> 4 & 0x7C);
            toAcc = true;
            if (s < 0x10 || (s >= 0x18 && s < 0x1C)) { static const int8_t k[7] = {ADD, SUB, MADD, MSUB, 0, 0, MUL}; kind = k[s >> 2]; src = s & 3; }
            else if (s == 0x1C || s == 0x1E) { kind = MUL; src = s == 0x1C ? SQ : SI; }
            else if (s >= 0x20 && s < 0x28) { static const int8_t k[4] = {ADD, MADD, SUB, MSUB}; kind = k[(s & 4) >> 1 | (s & 1)]; src = s & 2 ? SI : SQ; }
            else if (s == 0x28 || s == 0x29 || s == 0x2A || s == 0x2C || s == 0x2D) { static const int8_t k[6] = {ADD, MADD, MUL, -1, SUB, MSUB}; kind = k[s - 0x28]; src = FULL; }
            else if (s == 0x2E) { p.up = mac ? outer<true, true> : outer<true, false>; rd(p, 0, fs, 14); rd(p, 0, ft, 14); p.macWrite = lanes; }
            else if (s == 0x1F) { p.up = uclip; rd(p, 0, fs, 14); rd(p, 0, ft, 1); }
            else if (s == 0x2F || s == 0x30) p.up = unop;
            else if ((s >= 0x10 && s < 0x18) || s == 0x1D)
            {
                static const Fn f[8] = {itof<0>, itof<4>, itof<12>, itof<15>, ftoi<0>, ftoi<4>, ftoi<12>, ftoi<15>};
                p.up = s == 0x1D ? uabs : f[s - 0x10];
                p.kind = uint8_t(s == 0x1D ? 20 : s - 6);
                p.ud = ft ? ft : 32;
                rd(p, 0, fs, lanes);
                if (lanes && ft) p.wr[0] = {ft, lanes};
            }
            else p.flags |= F_BAD;
        }
        else p.flags |= F_BAD;
        if (kind >= 0)
        {
            p.up = pick(kind, src, toAcc, mac);
            p.kind = uint8_t(kind); p.src = uint8_t(src); p.toAcc = toAcc;
            p.macWrite = lanes != 0;
            rd(p, 0, fs, lanes);
            if (src < 4) rd(p, 0, ft, bc[src]); else if (src == FULL) rd(p, 0, ft, lanes); else if (src == SQ) p.flags |= F_READQ;
        }
        if (!p.up) p.up = unop;
    }

    static void lower(Pair &p, uint32_t l, uint32_t pc, bool &status)
    {
        p.lo = lnop;
        if (l == 0 || l == 0x8000033Cu) return;
        const uint8_t lanes = uint8_t(l >> 21 & 15), ft = uint8_t(l >> 16 & 31), fs = uint8_t(l >> 11 & 31);
        const uint8_t it = ft & 15, is = fs & 15, id = uint8_t(l >> 6 & 15);
        const int32_t imm11 = int32_t(l << 21) >> 21, imm15 = int16_t((l & 0x7FF) | (l >> 10 & 0x7800));
        static const uint8_t bc[4] = {8, 4, 2, 1};
        p.lm = lanes; p.ls = fs; p.lt = ft; p.ld = ft ? ft : 32; p.is = is; p.it = it; p.id = it ? it : 16; p.sel = lanes; p.imm = imm11;
        const uint16_t rs = uint16_t(is ? 1u << is : 0u), rt = uint16_t(it ? 1u << it : 0u);
        auto wrVf = [&] { if (ft && lanes) p.wr[1] = {ft, lanes}; };
        auto br = [&](Fn f, uint8_t kind) { p.lo = f; p.branch = kind; p.target = uint16_t((pc + 1 + imm11) & 0x7FF); p.imm = int32_t(pc + 2); };
        switch (l >> 25)
        {
        case 0x00: p.lo = lq; p.viRead = rs; wrVf(); return;
        case 0x01: p.lo = sq; p.viRead = rt; rd(p, 1, fs, lanes); return;
        case 0x04: p.lo = ilw; p.viRead = rs; p.viLate = rt; return;
        case 0x05: p.lo = isw; p.viRead = rs | rt; return;
        case 0x08: p.lo = iaddi; p.imm = imm15; p.viRead = rs; return;
        case 0x09: p.lo = iaddi; p.imm = -imm15; p.viRead = rs; return;
        case 0x10: p.lo = fceq; p.imm = l & 0xFFFFFF; return;
        case 0x11: p.lo = fcset; p.imm = l & 0xFFFFFF; return;
        case 0x12: p.lo = fcand; p.imm = l & 0xFFFFFF; return;
        case 0x13: p.lo = fcor; p.imm = l & 0xFFFFFF; return;
        case 0x14: case 0x15: case 0x16: case 0x17: status = true; p.flags |= F_BAD; return;
        case 0x18: p.lo = fmeq; p.macRead = true; p.viRead = rs; return;
        case 0x1A: p.lo = fmand; p.macRead = true; p.viRead = rs; return;
        case 0x1B: p.lo = fmor; p.macRead = true; p.viRead = rs; return;
        case 0x1C: p.lo = fcget; return;
        case 0x20: br(b_, 2); return;
        case 0x21: br(bal, 2); return;
        case 0x24: br(jr, 3); p.viRead = rs; return;
        case 0x25: br(jalr, 3); p.viRead = rs; return;
        case 0x28: br(ibeq, 1); p.viRead = rs | rt; return;
        case 0x29: br(ibne, 1); p.viRead = rs | rt; return;
        case 0x2C: br(ibltz, 1); p.viRead = rs; return;
        case 0x2D: br(ibgtz, 1); p.viRead = rs; return;
        case 0x2E: br(iblez, 1); p.viRead = rs; return;
        case 0x2F: br(ibgez, 1); p.viRead = rs; return;
        case 0x40: break;
        default: p.flags |= F_BAD; return;
        }
        const uint32_t f = l & 63;
        if (f < 0x3C)
        {
            if (f != 0x32) p.id = id ? id : 16;
            p.viRead = f == 0x32 ? rs : uint16_t(rs | rt);
            switch (f)
            {
            case 0x30: p.lo = iadd; return;
            case 0x31: p.lo = isub; return;
            case 0x32: p.lo = iaddi; p.imm = int32_t(l << 21) >> 27; return;
            case 0x34: p.lo = iand_; return;
            case 0x35: p.lo = ior_; return;
            default: p.flags |= F_BAD; return;
            }
        }
        auto efu = [&](Fn fn, uint8_t lanesRead) { p.lo = fn; p.flags |= F_EFU; rd(p, 1, fs, lanesRead); };
        const uint8_t one = bc[lanes & 3];
        switch ((l & 3) | (l >> 4 & 0x7C))
        {
        case 0x30: p.lo = move; rd(p, 1, fs, lanes); wrVf(); return;
        case 0x31: p.lo = mr32; rd(p, 1, fs, 15); wrVf(); return;
        case 0x34: p.lo = lqi; p.viRead = rs; wrVf(); return;
        case 0x35: p.lo = sqi; p.viRead = rt; rd(p, 1, fs, lanes); return;
        case 0x36: p.lo = lqd; p.viRead = rs; wrVf(); return;
        case 0x37: p.lo = sqd; p.viRead = rt; rd(p, 1, fs, lanes); return;
        case 0x38: p.lo = div_; p.flags |= F_SYNCQ; rd(p, 1, fs, one); rd(p, 1, ft, bc[lanes >> 2]); return;
        case 0x39: p.lo = sqrt_; p.flags |= F_SYNCQ; rd(p, 1, ft, bc[lanes >> 2]); return;
        case 0x3A: p.lo = rsqrt; p.flags |= F_SYNCQ; rd(p, 1, fs, one); rd(p, 1, ft, bc[lanes >> 2]); return;
        case 0x3B: p.flags |= F_SYNCQ; return;
        case 0x3C: p.lo = mtir; rd(p, 1, fs, one); return;
        case 0x3D: p.lo = mfir; p.viRead = rs; wrVf(); return;
        case 0x3E: p.lo = ilwr; p.viRead = rs; p.viLate = rt; return;
        case 0x3F: p.lo = iswr; p.viRead = rs | rt; return;
        case 0x40: p.lo = rnext; wrVf(); return;
        case 0x41: p.lo = rget; wrVf(); return;
        case 0x42: p.lo = rinit; rd(p, 1, fs, one); return;
        case 0x43: p.lo = rxor; rd(p, 1, fs, one); return;
        case 0x64: p.lo = mfp; wrVf(); return;
        case 0x68: p.lo = xtop; return;
        case 0x69: p.lo = xitop; return;
        case 0x6C: p.lo = xgkick; p.viRead = rs; return;
        case 0x70: efu(esadd, 14); return;
        case 0x71: efu(ersadd, 14); return;
        case 0x72: efu(eleng, 14); return;
        case 0x73: efu(erleng, 14); return;
        case 0x74: efu(eatanxy, 12); return;
        case 0x75: efu(eatanxz, 10); return;
        case 0x76: efu(esum, 15); return;
        case 0x77: efu(ersqrt, one); return;
        case 0x78: efu(esqrt, one); return;
        case 0x79: efu(esin, one); return;
        case 0x7A: efu(ercpr, one); return;
        case 0x7B: p.flags |= F_WAITP; return;
        case 0x7C: efu(eatan_, one); return;
        case 0x7D: efu(eexp, one); return;
        default: p.flags |= F_BAD; return;
        }
    }

    static bool waitsFor(const Pair &p, const Pair &before)
    {
        if (p.viRead & before.viLate) return true;
        for (const Acc &w : before.wr)
            if (w.lanes) for (const Acc &r : p.rd) if (r.reg == w.reg && (r.lanes & w.lanes)) return true;
        return false;
    }

    static void decodePair(Pair &p, const uint8_t *code, uint32_t pc, bool mac, bool &status)
    {
        uint32_t l, u;
        std::memcpy(&l, code + pc * 8, 4); std::memcpy(&u, code + pc * 8 + 4, 4);
        p = Pair{};
        upper(p, u, mac);
        if (u & 0x80000000u)
        {
            p.lo = lnop; p.flags |= F_IBIT;
            float f; std::memcpy(&f, &l, 4); f = opnd1(f); std::memcpy(&p.imm, &f, 4);
        }
        else lower(p, l, pc, status);
        if (u & 0x40000000u) p.flags |= F_EBIT;
        // Both halves read their registers before either writes.
        const uint8_t ur = p.wr[0].reg, lr = p.wr[1].reg;
        bool lowerNeedsOld = false, upperNeedsOld = false;
        if (ur) lowerNeedsOld = p.rd[2].reg == ur || p.rd[3].reg == ur;
        if (lr) upperNeedsOld = p.rd[0].reg == lr || p.rd[1].reg == lr;
        if (ur && ur == lr) { p.flags |= F_SHADOW; p.shadow = ur; p.wr[1] = {}; } // the upper's result wins
        else if (lowerNeedsOld && upperNeedsOld) { p.flags |= F_SHADOW; p.shadow = ur; }
        else if (lowerNeedsOld) p.flags |= F_LU;
    }

    // Can any instruction still see the MAC flags of pair pc? They are visible from 4 cycles after it to 4 cycles after
    // the next one that sets them; a stall only makes that fewer pairs. Unknown paths count as yes.
    static bool macSeen(const std::vector<Pair> &v, uint32_t pc, int left, int afterBranch, int &budget)
    {
        for (;;)
        {
            if (--budget < 0) return true;
            const Pair &p = v[pc];
            if (p.macRead) return true;
            if (p.flags & F_BAD) return true;
            if (left > 0) { if (--left == 0) return false; }
            else if (p.macWrite) left = 3;
            if (p.flags & F_EBIT) return true;
            if (afterBranch >= 0)
            {
                const Pair &b = v[uint32_t(afterBranch)];
                if (b.branch == 3) return true;
                if (b.branch == 1 && macSeen(v, b.target, left, -1, budget)) return true;
                pc = b.branch == 1 ? (pc + 1) & 0x7FF : b.target;
                afterBranch = -1;
                continue;
            }
            if (p.branch) afterBranch = int(pc);
            pc = (pc + 1) & 0x7FF;
        }
    }

    static void decode(Prog &g, const uint8_t *code)
    {
        constexpr uint32_t N = 2048;
        g.code.assign(code, code + N * 8);
        g.pairs.resize(N);
        bool status = false;
        for (uint32_t pc = 0; pc < N; ++pc) decodePair(g.pairs[pc], code, pc, false, status);
        std::vector<uint8_t> need(N);
        for (uint32_t pc = 0; pc < N; ++pc)
            if (g.pairs[pc].macWrite && !(g.pairs[pc].flags & F_EBIT))
            {
                int budget = 200, after = -1;
                if (g.pairs[pc].branch) after = int(pc);
                need[pc] = macSeen(g.pairs, (pc + 1) & 0x7FF, 0, after, budget);
            }
            else need[pc] = g.pairs[pc].macWrite;
        for (uint32_t pc = 0; pc < N; ++pc)
            if (need[pc]) decodePair(g.pairs[pc], code, pc, true, status);
        for (uint32_t pc = 0; pc < N; ++pc)
            for (uint32_t d = 1; d <= 3; ++d)
                if (waitsFor(g.pairs[pc], g.pairs[(pc - d) & 0x7FF])) g.pairs[pc].dep |= uint8_t(1u << (d - 1));
    }

    static uint64_t hashCode(const uint8_t *d)
    {
        uint64x2_t a = vdupq_n_u64(0x9E3779B97F4A7C15ull);
        uint64_t h0 = 1, h1 = 2, h2 = 3, h3 = 4;
        (void)a;
        for (uint32_t i = 0; i < 0x4000; i += 32)
        {
            uint64_t w[4]; std::memcpy(w, d + i, 32);
            h0 = (h0 ^ w[0]) * 0x9E3779B97F4A7C15ull; h1 = (h1 ^ w[1]) * 0xC2B2AE3D27D4EB4Full;
            h2 = (h2 ^ w[2]) * 0x165667B19E3779F9ull; h3 = (h3 ^ w[3]) * 0xD6E8FEB86659FD93ull;
            h0 ^= h0 >> 29; h1 ^= h1 >> 31; h2 ^= h2 >> 30; h3 ^= h3 >> 32;
        }
        return h0 + h1 * 3 + h2 * 5 + h3 * 7;
    }

#include "ps2_vu1_jit.inl"

    struct Machine
    {
        Jit jit;

        Ctx c;
        std::vector<std::unique_ptr<Prog>> progs;
        Prog *cur = nullptr;
        uint64_t curGen = ~0ull, tick = 0;
        uint64_t pairsRun = 0, runs = 0, decodes = 0, slowRuns = 0, ns = 0;

        Prog &program(const uint8_t *code, uint64_t gen)
        {
            if (cur && gen == curGen) return *cur;
            curGen = gen;
            const uint64_t h = hashCode(code);
            ++tick;
            for (auto &g : progs) if (g->hash == h && !std::memcmp(g->code.data(), code, 0x4000)) { g->used = tick; return *(cur = g.get()); }
            if (progs.size() >= 48)
            {
                auto old = std::min_element(progs.begin(), progs.end(), [](const auto &a, const auto &b) { return a->used < b->used; });
                progs.erase(old);
            }
            progs.push_back(std::make_unique<Prog>());
            cur = progs.back().get();
            cur->hash = h; cur->used = tick;
            decode(*cur, code);
            ++decodes;
            return *cur;
        }

        // false: hit something only the interpreter handles (nothing of it was executed yet: the state is at that pair)
        bool run(const Prog &g, uint32_t pc, uint64_t budget, const Jit::Key *from = nullptr)
        {
            const Pair *const pairs = g.pairs.data();
            uint64_t cyc = c.cyc, c1 = cyc - 8, c2 = cyc - 8, c3 = cyc - 8;
            const Pair none{};
            const Pair *h1 = &none, *h2 = &none, *h3 = &none;
            uint32_t join = 0;
            if (from) // going on where generated code stopped
            {
                if (from->l[0] != Jit::kNone) { h1 = pairs + from->l[0]; c1 = c.h[0]; }
                if (from->l[1] != Jit::kNone) { h2 = pairs + from->l[1]; c2 = c.h[1]; }
                if (from->l[2] != Jit::kNone) { h3 = pairs + from->l[2]; c3 = c.h[2]; }
                join = 3;
                c.bkReg = Jit::viSet(*h1); c.bkCyc = c1;
                if (from->kick) { c.kickIn = 1; c.ctl |= 4; }
            }
            uint64_t count = 0;
            bool ok = true;
            for (;;)
            {
                const Pair &p = pairs[pc];
                uint32_t dep = p.dep;
                if (__builtin_expect(join, 0))
                {
                    --join;
                    dep = uint32_t(waitsFor(p, *h1)) | uint32_t(waitsFor(p, *h2)) << 1 | uint32_t(waitsFor(p, *h3)) << 2;
                }
                if (dep)
                {
                    if ((dep & 1) && c1 + 4 > cyc) cyc = c1 + 4;
                    if ((dep & 2) && c2 + 4 > cyc) cyc = c2 + 4;
                    if ((dep & 4) && c3 + 4 > cyc) cyc = c3 + 4;
                }
                const uint32_t fl = p.flags;
                if (fl & F_WAIT)
                {
                    if (c.qPend)
                    {
                        if ((fl & F_SYNCQ) && c.qReady > cyc) cyc = c.qReady;
                        if (c.qReady <= cyc) { c.q = c.qNext; c.qPend = false; }
                    }
                    if ((fl & F_EFU) && c.efuReady > cyc) cyc = c.efuReady;
                    if ((fl & F_WAITP) && c.pn && c.pReady[c.pn - 1] > cyc) cyc = c.pReady[c.pn - 1];
                }
                c.cyc = cyc; c.prev = c1;
                if (__builtin_expect(fl & F_SPECIAL, 0))
                {
                    if (fl & F_BAD) { ok = false; break; }
                    if (fl & F_LU) { p.lo(c, p); p.up(c, p); }
                    else if (fl & F_SHADOW)
                    {
                        const float32x4_t old = c.vf[p.shadow];
                        p.up(c, p);
                        const float32x4_t res = c.vf[p.shadow];
                        c.vf[p.shadow] = old;
                        p.lo(c, p);
                        c.vf[p.shadow] = res;
                    }
                    else { p.up(c, p); p.lo(c, p); }
                    if (fl & F_IBIT) std::memcpy(&c.i, &p.imm, 4);
                    if ((fl & F_EBIT) && !c.endIn) { c.endIn = 2; c.ctl |= 2; }
                }
                else { p.up(c, p); p.lo(c, p); }
#ifdef VUTRACE
                for (const Acc &w : p.wr) if (w.lanes) vuTrace(1, pc, cyc, w.reg, w.lanes, reinterpret_cast<const float *>(&c.vf[w.reg]));
#endif
                h3 = h2; h2 = h1; h1 = &p;
                c3 = c2; c2 = c1; c1 = cyc; ++cyc;
                ++count;
                pc = (pc + 1) & 0x7FF;
                if (__builtin_expect(c.ctl, 0))
                {
                    if (c.kickIn && --c.kickIn == 0) sendKick(c);
                    if (c.branchIn && --c.branchIn == 0)
                    {
                        pc = c.target; join = 3;
                        if (cyc > budget) break;
                    }
                    if (c.endIn && --c.endIn == 0) break;
                    c.ctl = (c.branchIn ? 1u : 0u) | (c.endIn ? 2u : 0u) | (c.kickIn ? 4u : 0u);
                }
            }
            if (c.kickIn) sendKick(c);
            c.branchIn = c.endIn = 0; c.ctl = 0;
            c.pc = pc; c.cyc = cyc;
            finish();
            pairsRun += count;
            return ok;
        }

        void finish()
        {
            c.cyc += 64;
            if (c.qPend) { c.q = c.qNext; c.qPend = false; }
            commitP(c);
            c.efuReady = 0;
        }

        bool runJit(Prog &g, uint32_t pc, uint32_t maxCycles)
        {
            const uint64_t budget = c.cyc + maxCycles;
            if (!jit.start()) return run(g, pc, budget);
            if (jit.full()) { for (auto &q : progs) q->jit.reset(); jit.reset(); }
            if (!g.jit) g.jit = std::make_shared<Jit::Prog>();
            Jit::Prog &j = *static_cast<Jit::Prog *>(g.jit.get());
            c.kS = vdupq_n_u32(0x7F7FFFFFu); c.kU = vdupq_n_u32(0xFF7FFFFFu);
            static const uint32_t w[8] = {8, 4, 2, 1, 128, 64, 32, 16};
            c.kW[0] = vld1q_u32(w); c.kW[1] = vld1q_u32(w + 4);
            c.budget = budget; c.pairs = g.pairs.data();
            c.qReady = 0; c.qNext = c.q;
            const uint16_t none[3] = {Jit::kNone, Jit::kNone, Jit::kNone};
            Jit::Key k = Jit::normal(g.pairs, pc, none, false);
            for (;;)
            {
                const uint32_t *code = jit.code(j, g.pairs, k);
                const uint32_t why = reinterpret_cast<uint32_t (*)(Ctx *, const uint32_t *)>(jit.enterCode)(&c, code);
                k = jit.keys[c.exitKey];
                c.qPend = true; // the next Q may still be on its way (or be the same as Q)
                if (why == Jit::EX_END) { finish(); return true; }
                if (why == Jit::EX_BAD) return run(g, c.pc, budget, &k);
                k = Jit::normal(g.pairs, c.pc, k.l, k.kick);
            }
        }
    };

    static void in(Ctx &c, const VU1State &s)
    {
        std::memcpy(c.vf, s.vf, sizeof(s.vf));
        c.vf[0] = vsetq_lane_f32(1.0f, vdupq_n_f32(0.0f), 3);
        std::memcpy(&c.acc, s.acc, 16);
        std::memcpy(c.vi, s.vi, sizeof(s.vi)); c.vi[0] = 0;
        c.q = opnd1(s.q); c.p = s.p; c.i = opnd1(s.i); c.r = s.r;
        for (Flag &f : c.mac) f = Flag{0, s.mac};
        for (Flag &f : c.clip) f = Flag{0, s.clip};
        c.clipWork = s.clip;
        c.top = s.top; c.itop = s.itop;
        c.pn = 0; c.efuReady = 0; c.qPend = false; c.bkCyc = ~0ull; c.ctl = c.branchIn = c.endIn = c.kickIn = 0;
        c.cyc = s.cycles + 64;
    }
    static void out(const Ctx &c, VU1State &s)
    {
        std::memcpy(s.vf, c.vf, sizeof(s.vf));
        std::memcpy(s.acc, &c.acc, 16);
        std::memcpy(s.vi, c.vi, sizeof(s.vi)); s.vi[0] = 0;
        s.q = c.q; s.p = c.p; s.i = c.i; s.r = c.r;
        s.mac = c.mac[c.macN & 15].v; s.clip = c.clipWork;
        s.pc = c.pc * 8; s.cycles = c.cyc;
        s.ebit = false; s.haltAfterDelaySlot = false; s.branchPending = false;
    }

    // Dumps every n-th program run with its inputs (PS2X_VU_DUMP=<file>, PS2X_VU_DUMP_EVERY=<n>) for tools/vutest.
    static void dump(const VU1State &s, const uint8_t *code, const uint8_t *data)
    {
        static FILE *f = [] { const char *e = std::getenv("PS2X_VU_DUMP"); return e && *e ? std::fopen(e, "wb") : nullptr; }();
        static const int every = [] { const char *e = std::getenv("PS2X_VU_DUMP_EVERY"); return e ? std::max(1, std::atoi(e)) : 50; }();
        static int n = 0, kept = 0;
        if (!f || ++n % every || kept >= 1200) return;
        std::fwrite(&s, sizeof(s), 1, f); std::fwrite(code, 0x4000, 1, f); std::fwrite(data, 0x4000, 1, f);
        if (++kept % 50 == 0) std::fflush(f);
    }

    // Runs the program at s.pc. false: the interpreter must do it (or go on from where this stopped).
    static bool go(VU1State &s, uint8_t *code, uint8_t *data, GS &gs, PS2Memory *mem, uint32_t maxCycles)
    {
        static const bool off = [] { const char *e = std::getenv("PS2X_VU_SLOW"); return e && *e == '1'; }();
        dump(s, code, data);
        if (off || !mem || s.dBitEnabled || s.tBitEnabled || (s.pc & 7)) return false;
        static Machine m;
        const auto t0 = std::chrono::steady_clock::now();
        Prog &g = m.program(code, mem->getVU1CodeGeneration());
        in(m.c, s);
        m.c.data = data; m.c.gs = &gs; m.c.mem = mem;
        m.c.fpcr = getFpcr();
        setFpcr(vuFpcr(m.c.fpcr));
        static const bool noJit = [] { const char *e = std::getenv("PS2X_VU_JIT"); return e && *e == '0'; }();
        const uint32_t pc0 = (s.pc & 0x3FFFu) >> 3;
        const bool ok = noJit ? m.run(g, pc0, m.c.cyc + maxCycles) : m.runJit(g, pc0, maxCycles);
        setFpcr(m.c.fpcr);
        out(m.c, s);
        ++m.runs;
        if (!ok) ++m.slowRuns;
        const auto t1 = std::chrono::steady_clock::now();
        m.ns += uint64_t((t1 - t0).count());
        static auto last = t1;
        if (t1 - last >= std::chrono::seconds(5))
        {
            const double secs = std::chrono::duration<double>(t1 - last).count();
            std::fprintf(stderr, "[vu1] busy=%.0f%% runs/s=%.0f pairs/s=%.2fM %.1f ns/pair decodes/s=%.1f slow/s=%.0f\n", double(m.ns) / (secs * 1e7),
                         double(m.runs) / secs, double(m.pairsRun) / secs / 1e6, m.pairsRun ? double(m.ns) / double(m.pairsRun) : 0.0,
                         double(m.decodes) / secs, double(m.slowRuns) / secs);
            m.ns = m.runs = m.pairsRun = m.decodes = m.slowRuns = 0;
            last = t1;
        }
        return ok;
    }
}
