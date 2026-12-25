// A small MPEG-2 video decoder (ISO 13818-2 main profile, 4:2:0: I/P/B, frame and field pictures), for builds without
// FFmpeg (Android). feed() takes the elementary stream in pieces of any size; pictures come out in display order.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

namespace mpeg2_mini
{
    struct Picture
    {
        int width = 0, height = 0; // display size
        int strideY = 0;           // chroma stride is half
        int repeat = 0;            // extra fields, FFmpeg's repeat_pict
        int64_t pts = -1;
        bool progressive = true;
        std::vector<uint8_t> y, cb, cr;
    };

    // ---- variable length codes ---------------------------------------------------------------------------------------
    struct Vlc
    {
        struct E { int16_t v; int8_t n; };
        int bits;
        std::vector<E> t;
        explicit Vlc(int b) : bits(b), t(size_t(1) << b, E{-1, 0}) {}
        void add(const char *code, int v)
        {
            const int n = int(std::strlen(code));
            uint32_t c = 0;
            for (int i = 0; i < n; ++i) c = (c << 1) | uint32_t(code[i] == '1');
            const uint32_t first = c << (bits - n);
            for (uint32_t i = 0; i < (1u << (bits - n)); ++i)
            {
                if (t[first + i].n) std::abort(); // two codes with one prefix: a typo in the tables
                t[first + i] = E{int16_t(v), int8_t(n)};
            }
        }
    };

    struct Tables
    {
        Vlc inc{11}, typeI{2}, typeP{6}, typeB{6}, cbp{9}, motion{10}, dcY{9}, dcC{10};
        // run << 8 | level ; 0x7F00 = end of block, 0x7E00 = escape. The sign bit follows the code.
        Vlc ac0{16}, ac1{16};
        enum { EOB = 0x7F00, ESC = 0x7E00 };
        enum { INTRA = 1, PATTERN = 2, BACK = 4, FWD = 8, QUANT = 16 };

        Tables()
        {
            static const char *incs[] = {"1", "011", "010", "0011", "0010", "00011", "00010", "0000111", "0000110", "00001011", "00001010",
                "00001001", "00001000", "00000111", "00000110", "0000010111", "0000010110", "0000010101", "0000010100", "0000010011",
                "0000010010", "00000100011", "00000100010", "00000100001", "00000100000", "00000011111", "00000011110", "00000011101",
                "00000011100", "00000011011", "00000011010", "00000011001", "00000011000"};
            for (int i = 0; i < 33; ++i) inc.add(incs[i], i + 1);
            inc.add("00000001000", 34); // escape
            typeI.add("1", INTRA); typeI.add("01", INTRA | QUANT);
            typeP.add("1", FWD | PATTERN); typeP.add("01", PATTERN); typeP.add("001", FWD); typeP.add("00011", INTRA);
            typeP.add("00010", QUANT | FWD | PATTERN); typeP.add("00001", QUANT | PATTERN); typeP.add("000001", QUANT | INTRA);
            typeB.add("10", FWD | BACK); typeB.add("11", FWD | BACK | PATTERN); typeB.add("010", BACK); typeB.add("011", BACK | PATTERN);
            typeB.add("0010", FWD); typeB.add("0011", FWD | PATTERN); typeB.add("00011", INTRA); typeB.add("00010", QUANT | FWD | BACK | PATTERN);
            typeB.add("000011", QUANT | FWD | PATTERN); typeB.add("000010", QUANT | BACK | PATTERN); typeB.add("000001", QUANT | INTRA);
            static const struct { int v; const char *c; } cbps[] = {{60, "111"}, {4, "1101"}, {8, "1100"}, {16, "1011"}, {32, "1010"},
                {12, "10011"}, {48, "10010"}, {20, "10001"}, {40, "10000"}, {28, "01111"}, {44, "01110"}, {52, "01101"}, {56, "01100"},
                {1, "01011"}, {61, "01010"}, {2, "01001"}, {62, "01000"}, {24, "001111"}, {36, "001110"}, {3, "001101"}, {63, "001100"},
                {5, "0010111"}, {9, "0010110"}, {17, "0010101"}, {33, "0010100"}, {6, "0010011"}, {10, "0010010"}, {18, "0010001"},
                {34, "0010000"}, {7, "00011111"}, {11, "00011110"}, {19, "00011101"}, {35, "00011100"}, {13, "00011011"}, {49, "00011010"},
                {21, "00011001"}, {41, "00011000"}, {14, "00010111"}, {50, "00010110"}, {22, "00010101"}, {42, "00010100"}, {15, "00010011"},
                {51, "00010010"}, {23, "00010001"}, {43, "00010000"}, {25, "00001111"}, {37, "00001110"}, {26, "00001101"}, {38, "00001100"},
                {29, "00001011"}, {45, "00001010"}, {53, "00001001"}, {57, "00001000"}, {30, "00000111"}, {46, "00000110"}, {54, "00000101"},
                {58, "00000100"}, {31, "000000111"}, {47, "000000110"}, {55, "000000101"}, {59, "000000100"}, {27, "000000011"},
                {39, "000000010"}, {0, "000000001"}};
            for (auto &c : cbps) cbp.add(c.c, c.v);
            static const char *mvs[] = {"1", "01", "001", "0001", "000011", "0000101", "0000100", "0000011", "000001011", "000001010",
                "000001001", "0000010001", "0000010000", "0000001111", "0000001110", "0000001101", "0000001100"};
            for (int i = 0; i < 17; ++i) motion.add(mvs[i], i);
            static const char *ys[] = {"100", "00", "01", "101", "110", "1110", "11110", "111110", "1111110", "11111110", "111111110", "111111111"};
            static const char *cs[] = {"00", "01", "10", "110", "1110", "11110", "111110", "1111110", "11111110", "111111110", "1111111110", "1111111111"};
            for (int i = 0; i < 12; ++i) { dcY.add(ys[i], i); dcC.add(cs[i], i); }
            acTables();
        }

        struct Rl { int r, l; const char *c; };
        static void addAll(Vlc &v, const Rl *a, size_t n) { for (size_t i = 0; i < n; ++i) v.add(a[i].c, a[i].r << 8 | a[i].l); }
        void acTables()
        {
            static const Rl common[] = {{3, 3, "000000011100"}, {4, 3, "000000010010"}, {6, 2, "000000011110"}, {7, 2, "000000010101"},
                {8, 2, "000000010001"}, {17, 1, "000000011111"}, {18, 1, "000000011010"}, {19, 1, "000000011001"}, {20, 1, "000000010111"},
                {21, 1, "000000010110"}, {1, 6, "0000000010110"}, {1, 7, "0000000010101"}, {2, 5, "0000000010100"}, {3, 4, "0000000010011"},
                {5, 3, "0000000010010"}, {9, 2, "0000000010001"}, {10, 2, "0000000010000"}, {22, 1, "0000000011111"}, {23, 1, "0000000011110"},
                {24, 1, "0000000011101"}, {25, 1, "0000000011100"}, {26, 1, "0000000011011"}, {1, 8, "000000000011111"}, {1, 9, "000000000011110"},
                {1, 10, "000000000011101"}, {1, 11, "000000000011100"}, {1, 12, "000000000011011"}, {1, 13, "000000000011010"},
                {1, 14, "000000000011001"}, {1, 15, "0000000000010011"}, {1, 16, "0000000000010010"}, {1, 17, "0000000000010001"},
                {1, 18, "0000000000010000"}, {6, 3, "0000000000010100"}, {11, 2, "0000000000011010"}, {12, 2, "0000000000011001"},
                {13, 2, "0000000000011000"}, {14, 2, "0000000000010111"}, {15, 2, "0000000000010110"}, {16, 2, "0000000000010101"},
                {27, 1, "0000000000011111"}, {28, 1, "0000000000011110"}, {29, 1, "0000000000011101"}, {30, 1, "0000000000011100"},
                {31, 1, "0000000000011011"}};
            static const Rl b14[] = {{0, 1, "11"}, {1, 1, "011"}, {0, 2, "0100"}, {2, 1, "0101"}, {0, 3, "00101"}, {3, 1, "00111"}, {4, 1, "00110"},
                {1, 2, "000110"}, {5, 1, "000111"}, {6, 1, "000101"}, {7, 1, "000100"}, {0, 4, "0000110"}, {2, 2, "0000100"}, {8, 1, "0000111"},
                {9, 1, "0000101"}, {0, 5, "00100110"}, {0, 6, "00100001"}, {1, 3, "00100101"}, {3, 2, "00100100"}, {10, 1, "00100111"},
                {11, 1, "00100011"}, {12, 1, "00100010"}, {13, 1, "00100000"}, {0, 7, "0000001010"}, {1, 4, "0000001100"}, {2, 3, "0000001011"},
                {4, 2, "0000001111"}, {5, 2, "0000001001"}, {14, 1, "0000001110"}, {15, 1, "0000001101"}, {16, 1, "0000001000"},
                {0, 8, "000000011101"}, {0, 9, "000000011000"}, {0, 10, "000000010011"}, {0, 11, "000000010000"}, {1, 5, "000000011011"},
                {2, 4, "000000010100"}, {0, 12, "0000000011010"}, {0, 13, "0000000011001"}, {0, 14, "0000000011000"}, {0, 15, "0000000010111"}};
            static const Rl b15[] = {{0, 1, "10"}, {1, 1, "010"}, {0, 2, "110"}, {2, 1, "00101"}, {0, 3, "0111"}, {3, 1, "00111"}, {4, 1, "000110"},
                {1, 2, "00110"}, {5, 1, "000111"}, {6, 1, "0000110"}, {7, 1, "0000100"}, {0, 4, "11100"}, {2, 2, "0000111"}, {8, 1, "0000101"},
                {9, 1, "1111000"}, {0, 5, "11101"}, {0, 6, "000101"}, {1, 3, "1111001"}, {3, 2, "00100110"}, {10, 1, "1111010"},
                {11, 1, "00100001"}, {12, 1, "00100101"}, {13, 1, "00100100"}, {0, 7, "000100"}, {1, 4, "00100111"}, {2, 3, "11111100"},
                {4, 2, "11111101"}, {5, 2, "000000100"}, {14, 1, "000000101"}, {15, 1, "000000111"}, {16, 1, "0000001101"}, {0, 8, "1111011"},
                {0, 9, "1111100"}, {0, 10, "00100011"}, {0, 11, "00100010"}, {1, 5, "00100000"}, {2, 4, "0000001100"}, {0, 12, "11111010"},
                {0, 13, "11111011"}, {0, 14, "11111110"}, {0, 15, "11111111"}};
            for (Vlc *v : {&ac0, &ac1})
            {
                addAll(*v, common, sizeof(common) / sizeof(Rl));
                char c[17];
                auto bin = [&c](int value, int n) { for (int i = 0; i < n; ++i) c[i] = char('0' + ((value >> (n - 1 - i)) & 1)); c[n] = 0; return c; };
                for (int l = 16; l < 32; ++l) v->add(bin(47 - l, 14), l);
                for (int l = 32; l <= 40; ++l) v->add(bin(56 - l, 15), l);
                v->add("000001", ESC);
            }
            addAll(ac0, b14, sizeof(b14) / sizeof(Rl)); ac0.add("10", EOB);
            addAll(ac1, b15, sizeof(b15) / sizeof(Rl)); ac1.add("0110", EOB);
        }
    };

    inline const Tables &tables() { static const Tables t; return t; }

    struct Bits
    {
        const uint8_t *d = nullptr;
        size_t pos = 0, end = 0; // in bits; the data is followed by 16 zero bytes
        uint32_t peek(int n) const // n <= 32
        {
            uint64_t v = 0;
            const size_t p = std::min(pos, end) >> 3;
            std::memcpy(&v, d + p, 8);
            v = __builtin_bswap64(v) << (pos & 7);
            return uint32_t(v >> (64 - n));
        }
        void skip(int n) { pos += size_t(n); }
        uint32_t get(int n) { if (!n) return 0; const uint32_t v = peek(n); skip(n); return v; }
        int vlc(const Vlc &t)
        {
            const Vlc::E e = t.t[peek(t.bits)];
            skip(e.n ? e.n : 1);
            return e.v;
        }
        bool over() const { return pos > end; }
    };

    static const uint8_t kZigzag[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
        35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
    static const uint8_t kAlternate[64] = {0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
        51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63};
    static const uint8_t kIntraMatrix[64] = {8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
        22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83};
    static const uint8_t kNonLinearQ[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

    inline uint8_t clip8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

    // Separable integer IDCT (Chen-Wang), 11-bit constants, within IEEE 1180's error bounds.
    inline void idct(int16_t *b)
    {
        constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
        for (int i = 0; i < 8; ++i)
        {
            int16_t *p = b + i * 8;
            int x1 = p[4] << 11, x2 = p[6], x3 = p[2], x4 = p[1], x5 = p[7], x6 = p[5], x7 = p[3];
            if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) { const int16_t v = int16_t(p[0] << 3); for (int k = 0; k < 8; ++k) p[k] = v; continue; }
            int x0 = (p[0] << 11) + 128, x8 = W7 * (x4 + x5);
            x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
            x8 = W3 * (x6 + x7); x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
            x8 = x0 + x1; x0 -= x1; x1 = W6 * (x3 + x2); x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
            x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
            x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
            x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
            p[0] = int16_t((x7 + x1) >> 8); p[1] = int16_t((x3 + x2) >> 8); p[2] = int16_t((x0 + x4) >> 8); p[3] = int16_t((x8 + x6) >> 8);
            p[4] = int16_t((x8 - x6) >> 8); p[5] = int16_t((x0 - x4) >> 8); p[6] = int16_t((x3 - x2) >> 8); p[7] = int16_t((x7 - x1) >> 8);
        }
        for (int i = 0; i < 8; ++i)
        {
            int16_t *p = b + i;
            int x1 = p[32] << 8, x2 = p[48], x3 = p[16], x4 = p[8], x5 = p[56], x6 = p[40], x7 = p[24];
            int x0 = (p[0] << 8) + 8192, x8 = W7 * (x4 + x5) + 4;
            x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
            x8 = W3 * (x6 + x7) + 4; x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
            x8 = x0 + x1; x0 -= x1; x1 = W6 * (x3 + x2) + 4; x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
            x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
            x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
            x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
            p[0] = int16_t((x7 + x1) >> 14); p[8] = int16_t((x3 + x2) >> 14); p[16] = int16_t((x0 + x4) >> 14); p[24] = int16_t((x8 + x6) >> 14);
            p[32] = int16_t((x8 - x6) >> 14); p[40] = int16_t((x0 - x4) >> 14); p[48] = int16_t((x3 - x2) >> 14); p[56] = int16_t((x7 - x1) >> 14);
        }
    }

    class Decoder
    {
    public:
        using Out = std::deque<std::shared_ptr<Picture>>;

        void feed(const uint8_t *data, size_t size, int64_t pts, Out &out)
        {
            if (pts >= 0) m_pts.push_back({m_base + m_buf.size(), pts});
            m_buf.insert(m_buf.end(), data, data + size);
            scan(out, false);
        }

        void flush(Out &out)
        {
            scan(out, true);
            if (m_next && !m_nextShown) { out.push_back(m_next); m_nextShown = true; }
        }

        void reset() { *this = Decoder(); }

    private:
        using T = Tables;
        struct Pts { uint64_t at; int64_t pts; };
        std::vector<uint8_t> m_buf;
        uint64_t m_base = 0;     // stream offset of m_buf[0]
        size_t m_scanFrom = 0;   // m_buf is already searched up to here
        size_t m_unit = 0;       // start of the unit being collected (a start code, or 0)
        bool m_haveUnit = false;
        std::deque<Pts> m_pts;

        // sequence
        bool m_seq = false, m_mpeg2 = false, m_progSeq = true;
        int m_w = 0, m_h = 0, m_mbw = 0, m_mbh = 0;
        uint8_t m_qi[64], m_qn[64];
        // picture
        int m_type = 0, m_fcode[2][2] = {{15, 15}, {15, 15}}, m_dcPrec = 0, m_struct = 3;
        bool m_tff = false, m_fpfd = true, m_conceal = false, m_qtype = false, m_ivlc = false, m_alt = false, m_rff = false, m_prog = true;
        int64_t m_picPts = -1;
        bool m_picOpen = false, m_started = false;
        bool m_second = false; // the second field of a field-picture pair
        std::shared_ptr<Picture> m_cur, m_prev, m_next; // m_prev / m_next: the two reference pictures, in display order
        bool m_nextShown = true;
        bool m_firstFieldPending = false;

        // slice
        Bits b;
        int m_q = 0, m_dc[3] = {}, m_pmv[2][2][2] = {};
        struct Motion { int type = 2; int mv[2][2][2] = {}; int sel[2][2] = {}; int dmv[2] = {}; int dirs = 0; } m_m;
        int16_t m_blk[64];

        void scan(Out &out, bool all)
        {
            size_t i = m_scanFrom;
            const size_t n = m_buf.size();
            while (i + 4 <= n)
            {
                const uint8_t *p = static_cast<const uint8_t *>(std::memchr(m_buf.data() + i + 2, 1, n - i - 3));
                if (!p) { i = n - 3; break; }
                const size_t at = size_t(p - m_buf.data()) - 2;
                if (m_buf[at] || m_buf[at + 1]) { i = at + 1; continue; }
                if (m_haveUnit) unit(m_unit, at, out);
                m_unit = at; m_haveUnit = true;
                i = at + 3;
            }
            m_scanFrom = i;
            if (all && m_haveUnit)
            {
                unit(m_unit, n, out);
                endPicture(out);
                m_haveUnit = false;
            }
            const size_t drop = all ? n : (m_haveUnit ? m_unit : std::min(i, n));
            if (drop > 65536 || all)
            {
                m_buf.erase(m_buf.begin(), m_buf.begin() + std::ptrdiff_t(drop));
                m_base += drop; m_unit -= m_haveUnit ? drop : m_unit; m_scanFrom = m_scanFrom > drop ? m_scanFrom - drop : 0;
            }
        }

        std::vector<uint8_t> m_tmp;
        void unit(size_t from, size_t to, Out &out)
        {
            const int code = m_buf[from + 3];
            if (code >= 0x01 && code <= 0xAF && !m_picOpen) return;
            m_tmp.assign(m_buf.begin() + std::ptrdiff_t(from + 4), m_buf.begin() + std::ptrdiff_t(to));
            b.d = nullptr; b.pos = 0; b.end = m_tmp.size() * 8;
            m_tmp.resize(m_tmp.size() + 16, 0);
            b.d = m_tmp.data();
            if (code >= 0x01 && code <= 0xAF) { if (startPicture(out)) slice(code - 1); return; }
            if (code != 0xB5 && code != 0xB2) endPicture(out);
            switch (code)
            {
            case 0xB3: sequence(); break;
            case 0xB5: extension(); break;
            case 0x00: picture(m_base + from); break;
            default: break; // user data, group of pictures, sequence end
            }
        }

        void matrix(uint8_t *m) { for (int i = 0; i < 64; ++i) m[kZigzag[i]] = uint8_t(b.get(8)); }

        void sequence()
        {
            m_w = int(b.get(12)); m_h = int(b.get(12));
            b.skip(4 + 4 + 18 + 1 + 10 + 1);
            if (b.get(1)) matrix(m_qi); else std::memcpy(m_qi, kIntraMatrix, 64);
            if (b.get(1)) matrix(m_qn); else std::memset(m_qn, 16, 64);
            m_seq = m_w > 0 && m_h > 0;
            m_progSeq = true; m_mpeg2 = false;
            size();
        }

        void size()
        {
            const int mbw = (m_w + 15) / 16, mbh = m_progSeq ? (m_h + 15) / 16 : 2 * ((m_h + 31) / 32);
            if (mbw == m_mbw && mbh == m_mbh) return;
            m_mbw = mbw; m_mbh = mbh;
            m_prev.reset(); m_cur.reset();
            if (m_nextShown) m_next.reset();
        }

        void extension()
        {
            switch (b.get(4))
            {
            case 1: // sequence
                m_mpeg2 = true;
                b.skip(8); m_progSeq = b.get(1); b.skip(2);
                m_w |= int(b.get(2)) << 12; m_h |= int(b.get(2)) << 12;
                size();
                break;
            case 3: // quant matrices
                if (b.get(1)) matrix(m_qi);
                if (b.get(1)) matrix(m_qn);
                break;
            case 8: // picture coding
                for (int s = 0; s < 2; ++s) for (int t = 0; t < 2; ++t) m_fcode[s][t] = int(b.get(4));
                m_dcPrec = int(b.get(2)); m_struct = int(b.get(2)); m_tff = b.get(1); m_fpfd = b.get(1); m_conceal = b.get(1);
                m_qtype = b.get(1); m_ivlc = b.get(1); m_alt = b.get(1); m_rff = b.get(1); b.skip(1); m_prog = b.get(1);
                break;
            default: break;
            }
        }

        void picture(uint64_t at)
        {
            if (!m_seq) return;
            b.skip(10); m_type = int(b.get(3));
            m_struct = 3; m_fpfd = true; m_dcPrec = 0; m_conceal = m_qtype = m_ivlc = m_alt = m_rff = false; m_prog = true; m_tff = false;
            m_picPts = -1;
            while (!m_pts.empty() && m_pts.front().at <= at) { m_picPts = m_pts.front().pts; m_pts.pop_front(); }
            m_picOpen = m_type >= 1 && m_type <= 3;
            m_started = false;
        }

        // First slice of a picture: all its headers are known now.
        bool startPicture(Out &out)
        {
            if (m_started) return m_cur != nullptr;
            m_started = true;
            if (!m_mpeg2 || m_struct == 0) { m_picOpen = false; return false; } // MPEG-1: not used on this console's discs
            m_second = m_struct != 3 && m_firstFieldPending && m_cur;
            if (m_second) { m_firstFieldPending = false; return true; }
            m_firstFieldPending = m_struct != 3;
            // references missing (the stream was joined in the middle)
            if ((m_type == 2 && !m_next) || (m_type == 3 && (!m_prev || !m_next))) { m_cur.reset(); m_picOpen = false; m_firstFieldPending = false; return false; }
            m_cur = std::make_shared<Picture>();
            Picture &p = *m_cur;
            p.width = m_w; p.height = m_h; p.strideY = m_mbw * 16; p.pts = m_picPts;
            p.progressive = m_prog || m_progSeq;
            p.repeat = !m_rff ? 0 : m_progSeq ? (m_tff ? 4 : 2) : m_prog ? 1 : 0;
            const size_t ny = size_t(m_mbw) * size_t(m_mbh) * 256;
            const Picture *from = m_type == 3 ? m_prev.get() : m_next.get(); // a lost slice shows the reference picture
            if (from) { p.y = from->y; p.cb = from->cb; p.cr = from->cr; }
            else { p.y.assign(ny, 16); p.cb.assign(ny / 4, 128); p.cr.assign(ny / 4, 128); }
            if (m_type != 3)
            {
                if (m_next && !m_nextShown) out.push_back(m_next);
                m_prev = m_next; m_next = m_cur; m_nextShown = false;
            }
            return true;
        }

        void endPicture(Out &out)
        {
            if (!m_picOpen) return;
            m_picOpen = false;
            if (m_cur && m_type == 3 && !m_firstFieldPending) { out.push_back(m_cur); m_cur.reset(); }
        }

        // ---- slices ---------------------------------------------------------------------------------------------------
        void resetDc() { m_dc[0] = m_dc[1] = m_dc[2] = 1 << (7 + m_dcPrec); }
        void quant() { const int c = int(b.get(5)); m_q = m_qtype ? kNonLinearQ[c] : c * 2; }

        void slice(int row)
        {
            const T &t = tables();
            const int rows = m_struct == 3 ? m_mbh : m_mbh / 2;
            if (row >= rows) return;
            quant();
            while (b.get(1)) b.skip(8);
            resetDc(); std::memset(m_pmv, 0, sizeof(m_pmv));
            int addr = row * m_mbw - 1;
            bool first = true;
            while (!b.over())
            {
                int inc = 0, v;
                while ((v = b.vlc(t.inc)) == 34) inc += 33;
                if (v < 0) return;
                inc += v;
                if (first) { addr += inc; first = false; }
                else
                {
                    for (int i = 1; i < inc; ++i) { if (++addr >= rows * m_mbw) return; skipped(addr); }
                    ++addr;
                }
                if (addr >= rows * m_mbw || !macroblock(addr)) return;
                if (b.peek(23) == 0) return;
            }
        }

        void skipped(int addr)
        {
            resetDc();
            if (m_type == 1) return;
            Motion m;
            m.type = m_struct == 3 ? 2 : 1;
            if (m_type == 2) { std::memset(m_pmv, 0, sizeof(m_pmv)); m.dirs = T::FWD; }
            else
            {
                m.dirs = m_m.dirs;
                for (int s = 0; s < 2; ++s) for (int k = 0; k < 2; ++k) m.mv[0][s][k] = m_pmv[0][s][k];
            }
            m.sel[0][0] = m.sel[0][1] = m_struct == 2;
            predict(m, addr % m_mbw, addr / m_mbw);
        }

        void vector(int r, int s, bool halve, bool dual)
        {
            const T &t = tables();
            for (int k = 0; k < 2; ++k)
            {
                const int rs = m_fcode[s][k] - 1;
                const int code = std::max(0, b.vlc(t.motion));
                int delta = 0;
                if (code)
                {
                    const bool neg = b.get(1);
                    delta = ((code - 1) << rs) + (rs > 0 ? int(b.get(rs)) : 0) + 1;
                    if (neg) delta = -delta;
                }
                if (dual) m_m.dmv[k] = b.get(1) ? (b.get(1) ? -1 : 1) : 0;
                const bool half = halve && k == 1;
                const int high = 16 << rs;
                int v = (half ? m_pmv[r][s][k] >> 1 : m_pmv[r][s][k]) + delta;
                if (v < -high) v += 2 * high; else if (v >= high) v -= 2 * high;
                m_m.mv[r][s][k] = v;
                m_pmv[r][s][k] = half ? v * 2 : v;
            }
        }

        void vectors(int s)
        {
            const bool frame = m_struct == 3;
            const bool dual = m_m.type == 3;
            if ((frame && m_m.type == 1) || (!frame && m_m.type == 2)) // two vectors
                for (int r = 0; r < 2; ++r) { m_m.sel[r][s] = int(b.get(1)); vector(r, s, frame, false); }
            else
            {
                if (!frame && !dual) m_m.sel[0][s] = int(b.get(1));
                vector(0, s, frame && dual, dual);
                m_pmv[1][s][0] = m_pmv[0][s][0]; m_pmv[1][s][1] = m_pmv[0][s][1];
            }
        }

        bool macroblock(int addr)
        {
            const T &t = tables();
            const int mx = addr % m_mbw, my = addr / m_mbw;
            const int type = b.vlc(m_type == 1 ? t.typeI : m_type == 2 ? t.typeP : t.typeB);
            if (type < 0) return false;
            const bool frame = m_struct == 3, intra = type & T::INTRA;
            m_m.type = frame ? 2 : 1;
            if (type & (T::FWD | T::BACK))
            {
                if (!frame || !m_fpfd) m_m.type = int(b.get(2));
                if (m_m.type == 0) return false;
            }
            const bool fieldDct = frame && !m_fpfd && (type & (T::INTRA | T::PATTERN)) && b.get(1);
            if (type & T::QUANT) quant();
            if ((type & T::FWD) || (intra && m_conceal)) vectors(0);
            if (type & T::BACK) vectors(1);
            if (intra && m_conceal) b.skip(1);
            int cbp = intra ? 63 : 0;
            if (type & T::PATTERN) { cbp = b.vlc(t.cbp); if (cbp < 0) return false; }

            if (intra) { if (!m_conceal) std::memset(m_pmv, 0, sizeof(m_pmv)); m_m.dirs = 0; }
            else
            {
                resetDc();
                m_m.dirs = type & (T::FWD | T::BACK);
                if (m_type == 2 && !m_m.dirs)
                {
                    std::memset(m_pmv, 0, sizeof(m_pmv));
                    std::memset(m_m.mv, 0, sizeof(m_m.mv));
                    m_m.sel[0][0] = m_struct == 2;
                    m_m.dirs = T::FWD;
                }
                predict(m_m, mx, my);
            }

            Picture &p = *m_cur;
            const int pic = frame ? 0 : 1; // field pictures write every other line
            const int bottom = m_struct == 2;
            for (int i = 0; i < 6; ++i)
            {
                if (!(cbp & (32 >> i))) continue;
                const int cc = i < 4 ? 0 : i - 3;
                if (!block(intra, cc)) return false;
                const int base = cc ? p.strideY / 2 : p.strideY;
                uint8_t *plane = cc == 0 ? p.y.data() : cc == 1 ? p.cb.data() : p.cr.data();
                int stride = base << pic;
                uint8_t *d = plane + (bottom ? base : 0) + (cc ? my * 8 * stride + mx * 8 : my * 16 * stride + mx * 16 + (i & 1) * 8);
                if (!cc)
                {
                    if (fieldDct) { d += (i >> 1) * stride; stride *= 2; }
                    else d += (i >> 1) * 8 * stride;
                }
                for (int y = 0; y < 8; ++y, d += stride)
                    for (int x = 0; x < 8; ++x) d[x] = intra ? clip8(m_blk[y * 8 + x]) : clip8(d[x] + m_blk[y * 8 + x]);
            }
            return !b.over();
        }

        bool block(bool intra, int cc)
        {
            const T &t = tables();
            std::memset(m_blk, 0, sizeof(m_blk));
            const uint8_t *scan = m_alt ? kAlternate : kZigzag;
            const uint8_t *w = intra ? m_qi : m_qn;
            int i = 0, sum = 0;
            if (intra)
            {
                const int n = b.vlc(cc ? t.dcC : t.dcY);
                if (n < 0) return false;
                if (n) { int v = int(b.get(n)); if (v < (1 << (n - 1))) v -= (1 << n) - 1; m_dc[cc] += v; }
                m_blk[0] = int16_t(std::clamp(m_dc[cc] * (8 >> m_dcPrec), -2048, 2047));
                sum = m_blk[0]; i = 1;
            }
            const Vlc &ac = intra && m_ivlc ? t.ac1 : t.ac0;
            bool firstCoef = !intra;
            for (;;)
            {
                int run, level;
                bool neg;
                if (firstCoef && b.peek(1)) { b.skip(1); run = 0; level = 1; neg = b.get(1); }
                else
                {
                    const int e = b.vlc(ac);
                    if (e < 0) return false;
                    if (e == T::EOB) break;
                    if (e == T::ESC)
                    {
                        run = int(b.get(6)); level = int(b.get(12));
                        neg = level >= 2048; if (neg) level = 4096 - level;
                    }
                    else { run = e >> 8; level = e & 255; neg = b.get(1); }
                }
                firstCoef = false;
                i += run;
                if (i > 63) return false;
                const int at = scan[i++];
                int v = intra ? (level * w[at] * m_q) >> 4 : ((2 * level + 1) * w[at] * m_q) >> 5;
                v = neg ? std::max(-v, -2048) : std::min(v, 2047);
                m_blk[at] = int16_t(v);
                sum += v;
            }
            if (!(sum & 1)) m_blk[63] ^= 1; // mismatch control
            idct(m_blk);
            return true;
        }

        // ---- motion compensation -------------------------------------------------------------------------------------------
        static void mc(uint8_t *d, const uint8_t *s, int stride, int w, int h, int hx, int hy, bool avg)
        {
            for (int y = 0; y < h; ++y, d += stride, s += stride)
            {
                const uint8_t *n = s + stride;
                uint8_t row[16];
                if (!hx && !hy) std::memcpy(row, s, size_t(w));
                else if (!hy) for (int x = 0; x < w; ++x) row[x] = uint8_t((s[x] + s[x + 1] + 1) >> 1);
                else if (!hx) for (int x = 0; x < w; ++x) row[x] = uint8_t((s[x] + n[x] + 1) >> 1);
                else for (int x = 0; x < w; ++x) row[x] = uint8_t((s[x] + s[x + 1] + n[x] + n[x + 1] + 2) >> 2);
                if (avg) for (int x = 0; x < w; ++x) d[x] = uint8_t((d[x] + row[x] + 1) >> 1);
                else std::memcpy(d, row, size_t(w));
            }
        }

        // sf / df: -1 the whole frame, else the field read / written. x, y, h in lines of that frame or field.
        void part(const Picture &ref, int sf, int df, int x, int y, int h, int vx, int vy, bool avg)
        {
            for (int c = 0; c < 3; ++c)
            {
                const int sh = c ? 1 : 0;
                const int base = ref.strideY >> sh;
                const int stride = df >= 0 ? base * 2 : base;
                const int pw = base, ph = ((m_mbh * 16) >> sh) >> (df >= 0 ? 1 : 0);
                const int mx = c ? vx / 2 : vx, my = c ? vy / 2 : vy;
                const int w = 16 >> sh, hh = h >> sh, px = x >> sh, py = y >> sh;
                int hx = mx & 1, hy = my & 1;
                int sx = px + (mx >> 1), sy = py + (my >> 1);
                if (sx < 0) { sx = 0; hx = 0; } else if (sx + w + hx > pw) { sx = pw - w; hx = 0; }
                if (sy < 0) { sy = 0; hy = 0; } else if (sy + hh + hy > ph) { sy = ph - hh; hy = 0; }
                const uint8_t *s = c == 0 ? ref.y.data() : c == 1 ? ref.cb.data() : ref.cr.data();
                uint8_t *d = c == 0 ? m_cur->y.data() : c == 1 ? m_cur->cb.data() : m_cur->cr.data();
                mc(d + (df == 1 ? base : 0) + py * stride + px, s + (sf == 1 ? base : 0) + sy * stride + sx, stride, w, hh, hx, hy, avg);
            }
        }

        // The reference a field picture reads: the second field of a P frame may read the first one, in the same frame.
        const Picture &fieldRef(int s, int parity)
        {
            if (m_type == 3) return s ? *m_next : *m_prev;
            if (m_second && parity != int(m_struct == 2)) return *m_cur;
            return *(m_prev ? m_prev : m_next);
        }

        static int dualScale(int v, int m) { return (v * m + (v > 0)) >> 1; }

        void predict(const Motion &m, int mx, int my)
        {
            const int x = mx * 16;
            bool avg = false;
            for (int s = 0; s < 2; ++s)
            {
                if (!(m.dirs & (s ? T::BACK : T::FWD))) continue;
                if (m_struct == 3)
                {
                    const Picture *rp = m_type == 3 ? (s ? m_next.get() : m_prev.get()) : m_prev.get();
                    if (!rp) return;
                    const Picture &ref = *rp;
                    if (m.type == 2) part(ref, -1, -1, x, my * 16, 16, m.mv[0][s][0], m.mv[0][s][1], avg);
                    else if (m.type == 1) { for (int r = 0; r < 2; ++r) part(ref, m.sel[r][s], r, x, my * 8, 8, m.mv[r][s][0], m.mv[r][s][1], avg); }
                    else
                        for (int r = 0; r < 2; ++r) // dual prime: the same-parity field, averaged with the opposite one
                        {
                            const int k = (r == 0) == m_tff ? 1 : 3;
                            part(ref, r, r, x, my * 8, 8, m.mv[0][0][0], m.mv[0][0][1], false);
                            part(ref, !r, r, x, my * 8, 8, dualScale(m.mv[0][0][0], k) + m.dmv[0], dualScale(m.mv[0][0][1], k) + m.dmv[1] + (r ? 1 : -1), true);
                        }
                }
                else
                {
                    const int f = m_struct == 2;
                    if (m.type == 1) part(fieldRef(s, m.sel[0][s]), m.sel[0][s], f, x, my * 16, 16, m.mv[0][s][0], m.mv[0][s][1], avg);
                    else if (m.type == 2) { for (int r = 0; r < 2; ++r) part(fieldRef(s, m.sel[r][s]), m.sel[r][s], f, x, my * 16 + r * 8, 8, m.mv[r][s][0], m.mv[r][s][1], avg); }
                    else
                    {
                        part(fieldRef(0, f), f, f, x, my * 16, 16, m.mv[0][0][0], m.mv[0][0][1], false);
                        part(fieldRef(0, !f), !f, f, x, my * 16, 16, dualScale(m.mv[0][0][0], 1) + m.dmv[0], dualScale(m.mv[0][0][1], 1) + m.dmv[1] + (f ? 1 : -1), true);
                    }
                }
                avg = true;
            }
        }
    };

    // BT.601 studio range to RGBA, opaque.
    inline void toRgba(const Picture &p, uint8_t *out)
    {
        for (int y = 0; y < p.height; ++y)
        {
            const uint8_t *ly = p.y.data() + size_t(y) * size_t(p.strideY);
            const size_t c = size_t(p.progressive ? y >> 1 : ((y >> 2) * 2 + (y & 1))) * size_t(p.strideY / 2);
            const uint8_t *lb = p.cb.data() + c, *lr = p.cr.data() + c;
            for (int x = 0; x < p.width; ++x, out += 4)
            {
                const int l = (ly[x] - 16) * 76309, u = lb[x >> 1] - 128, v = lr[x >> 1] - 128;
                out[0] = clip8((l + 104597 * v + 32768) >> 16);
                out[1] = clip8((l - 25675 * u - 53279 * v + 32768) >> 16);
                out[2] = clip8((l + 132201 * u + 32768) >> 16);
                out[3] = 255;
            }
        }
    }
}
