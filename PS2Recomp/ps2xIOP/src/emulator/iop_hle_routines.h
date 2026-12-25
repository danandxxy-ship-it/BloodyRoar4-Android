#pragma once

// Native replacements for hot IOP guest routines (game IRX code that the interpreter spends most
// of its time in). Each one is only used when the guest code at its address matches the expected
// instructions word for word, and it charges the same IOP cycles the interpreted code would take,
// so timing seen by the IOP threads does not change.

#include <cstdint>
#include <cstring>
#include <iterator>

namespace ps2x::iop::detail::hle
{
    // NBA Street V3 (SLUS-21126) EA sound driver, software mixer at IOP 0x00052D50: for 2 time
    // halves x 2 channels it resamples 192 input samples (16-bit source + 32-bit accumulators
    // >> 7, accumulators cleared after use) into 256 clamped 16-bit output samples (3:4 linear
    // interpolation, carrying the last sample of each channel in a table). a0 = source, a1 = output.
    constexpr uint32_t kEaMixerAddress = 0x00052D50u;

    struct GuestWord
    {
        uint32_t address;
        uint32_t value;
    };
    // Prologue (with the three hard-coded table addresses), head and inner loop.
    constexpr GuestWord kEaMixerSignature[] = {
        {0x52D50u, 0x27BDFFD8u}, {0x52D54u, 0xAFB40020u}, {0x52D58u, 0x0080A021u}, {0x52D5Cu, 0x00A05021u},
        {0x52D6Cu, 0x3C020006u}, {0x52D74u, 0x2453E278u}, {0x52D8Cu, 0x2447A300u}, {0x52DB4u, 0x2467A2F8u},
        {0x52E1Cu, 0x8C6500C8u}, {0x52E34u, 0x000211C3u}, {0x52F14u, 0x8D8202FCu}, {0x52F18u, 0x8564017Eu},
        {0x52F6Cu, 0x240B00F8u}, {0x52F70u, 0x8CE20000u}, {0x52FB0u, 0xACE00000u}, {0x53054u, 0x8CE2000Cu},
        {0x530A0u, 0x0561FFB3u}, {0x530A8u, 0xAD8002FCu}, {0x530E0u, 0x03E00008u}, {0x530E4u, 0x27BD0028u},
    };
    // Instructions the interpreter executes for one call (prologue/epilogue + 4 blocks).
    constexpr uint32_t kEaMixerCycles = 34u + 4u * (90u + 63u * 44u + 6u) + 10u;

    inline bool eaMixerMatches(const uint8_t *ram)
    {
        for (const GuestWord &word : kEaMixerSignature)
        {
            uint32_t value;
            std::memcpy(&value, ram + word.address, sizeof(value));
            if (value != word.value)
                return false;
        }
        return true;
    }

    // The guest's 40-byte stack frame (saved s0-s4 and the two index tables), dead after it
    // returns; written anyway so memory ends up byte-identical to the interpreted run.
    inline void eaMixerStackFrame(uint8_t *ram, uint32_t sp, const uint32_t savedS0toS4[5])
    {
        uint8_t *frame = ram + ((sp - 40u) & 0x1FFFFFu);
        std::memcpy(frame + 0, ram + 0x5A300u, 8);
        std::memcpy(frame + 8, ram + 0x5A2F8u, 8);
        for (int i = 0; i < 5; ++i)
            std::memcpy(frame + 16 + 4 * i, &savedS0toS4[i], 4);
    }

    // ram: the 2 MB IOP RAM. Mirrors the guest code exactly (same reads, writes and order).
    inline void eaMixer(uint8_t *ram, uint32_t source, uint32_t output)
    {
        auto at = [ram](uint32_t address) { return ram + (address & 0x1FFFFFu); };
        auto s16 = [&](uint32_t address) -> int32_t { int16_t v; std::memcpy(&v, at(address), 2); return v; };
        auto u16 = [&](uint32_t address) -> uint16_t { uint16_t v; std::memcpy(&v, at(address), 2); return v; };
        auto acc = [&](uint32_t address) -> int32_t { int32_t v; std::memcpy(&v, at(address), 4); return v >> 7; };
        auto put16 = [&](uint32_t address, uint16_t v) { std::memcpy(at(address), &v, 2); };
        auto zero32 = [&](uint32_t address) { const uint32_t z = 0; std::memcpy(at(address), &z, 4); };
        auto clamp16 = [&](uint32_t address, int32_t v) {
            put16(address, static_cast<uint16_t>(v < -32768 ? -32768 : (v > 32767 ? 32767 : v)));
        };

        constexpr uint32_t kAccTables = 0x5E278u; // s3: accumulator buffer pointers at +200
        constexpr uint32_t kLastSample = 0x5E298u; // t8: last output sample per channel
        int16_t sourceIndex[4], accIndex[4];       // the 8-byte tables copied to the stack
        std::memcpy(sourceIndex, at(0x5A300u), sizeof(sourceIndex));
        std::memcpy(accIndex, at(0x5A2F8u), sizeof(accIndex));

        uint32_t out = output;
        for (uint32_t half = 0; half < 2u; ++half)
        {
            for (uint32_t channel = 0; channel < 2u; ++channel)
            {
                const uint32_t k = half * 2u + channel;
                const uint32_t last = kLastSample + channel * 2u;
                uint32_t accBase;
                std::memcpy(&accBase, at(kAccTables + static_cast<uint32_t>(static_cast<int32_t>(accIndex[k]) * 4) + 200u), 4);
                const uint32_t accs = accBase + half * 768u;
                const uint32_t src = source + static_cast<uint32_t>(static_cast<int32_t>(sourceIndex[k]) * 2);

                // Head: output 0..3 from the previous block's last sample and inputs 0..2.
                put16(out, u16(last));
                const int32_t prev = s16(last);
                const int32_t x0 = s16(src) + acc(accs);
                clamp16(out + 2u, (prev + 3 * x0) >> 2);
                const int32_t x1 = s16(src + 2u) + acc(accs + 4u);
                zero32(accs);
                clamp16(out + 4u, (x0 + x1) >> 1);
                zero32(accs + 4u);
                clamp16(out + 6u, (3 * x1 + s16(src + 4u) + acc(accs + 8u)) >> 2);
                clamp16(last, s16(src + 382u) + acc(accs + 764u));

                // Body: 63 x (3 inputs -> 4 outputs), outputs 4..255.
                uint32_t in = src + 4u, a = accs + 8u, o = out + 8u;
                for (int count = 248; count >= 0; count -= 4)
                {
                    const int32_t y0 = s16(in) + acc(a);
                    clamp16(o, y0);
                    const int32_t raw1 = acc(a + 4u);
                    zero32(a);
                    const int32_t y1 = s16(in + 2u) + raw1;
                    clamp16(o + 2u, (y0 + 3 * y1) >> 2);
                    const int32_t raw2 = acc(a + 8u);
                    zero32(a + 4u);
                    const int32_t y2 = s16(in + 4u) + raw2;
                    clamp16(o + 4u, (y1 + y2) >> 1);
                    zero32(a + 8u);
                    const int32_t raw3 = s16(in + 6u);
                    clamp16(o + 6u, (3 * y2 + raw3 + acc(a + 12u)) >> 2);
                    in += 6u;
                    a += 12u;
                    o += 8u;
                }
                zero32(accs + 764u);
                out += 512u;
            }
        }
    }

    // NBA Street V3's libsd.irx (loaded at 0x47500): the parameter/address accessors EA's sound
    // driver calls for every voice on every update (~90% of the IOP's time went to them and to
    // their caller). Signature words exclude the relocated lui/lw pair that loads the register
    // table pointer; the table address is read back from those two instructions.
    enum class LibsdRoutine : uint8_t
    {
        None,
        SetParam, // sceSdSetParam, export 5
        GetParam, // sceSdGetParam, export 6
        SetAddr,  // sceSdSetAddr, export 9
        GetAddr,  // sceSdGetAddr, export 10
    };
    struct LibsdRoutineInfo
    {
        LibsdRoutine routine;
        uint32_t address;
        uint32_t luiAddress; // lui (relocated high half of the register table)
        uint32_t lwAddress;  // lw (relocated low half)
        const GuestWord *signature;
        size_t signatureWords;
    };
    constexpr GuestWord kLibsdSetParamSignature[] = {
        {0x4AB60u, 0x30860001u}, {0x4AB64u, 0x30830080u}, {0x4AB68u, 0x0003182Bu}, {0x4AB6Cu, 0x00031140u}, {0x4AB70u, 0x00431023u}, {0x4AB74u, 0x00021080u}, {0x4AB78u, 0x00431023u}, {0x4AB7Cu, 0x000210C0u}, {0x4AB80u, 0x24030400u}, {0x4AB84u, 0x00621823u}, {0x4AB88u, 0x00C30018u}, {0x4AB8Cu, 0x00041182u}, {0x4AB90u, 0x304203FCu}, {0x4AB94u, 0x3084003Eu}, {0x4AB98u, 0x000420C0u}, {0x4ABA0u, 0x00220821u}, {0x4ABA8u, 0x00003812u}, {0x4ABACu, 0x00471021u}, {0x4ABB0u, 0x00441021u}, {0x4ABB4u, 0x03E00008u}, {0x4ABB8u, 0xA4450000u}};
    constexpr GuestWord kLibsdGetParamSignature[] = {
        {0x4ABBCu, 0x30850001u}, {0x4ABC0u, 0x30830080u}, {0x4ABC4u, 0x0003182Bu}, {0x4ABC8u, 0x00031140u}, {0x4ABCCu, 0x00431023u}, {0x4ABD0u, 0x00021080u}, {0x4ABD4u, 0x00431023u}, {0x4ABD8u, 0x000210C0u}, {0x4ABDCu, 0x24030400u}, {0x4ABE0u, 0x00621823u}, {0x4ABE4u, 0x00A30018u}, {0x4ABE8u, 0x00041182u}, {0x4ABECu, 0x304203FCu}, {0x4ABF0u, 0x3084003Eu}, {0x4ABF4u, 0x000420C0u}, {0x4ABFCu, 0x00220821u}, {0x4AC04u, 0x00003012u}, {0x4AC08u, 0x00461021u}, {0x4AC0Cu, 0x00822021u}, {0x4AC10u, 0x94820000u}, {0x4AC14u, 0x03E00008u}, {0x4AC18u, 0x00000000u}};
    constexpr GuestWord kLibsdSetAddrSignature[] = {
        {0x4AC8Cu, 0x00A03021u}, {0x4AC90u, 0x00041182u}, {0x4AC94u, 0x304203FCu}, {0x4AC98u, 0x30830001u}, {0x4ACA0u, 0x00A22821u}, {0x4ACA8u, 0x00031A80u}, {0x4ACACu, 0x00A32821u}, {0x4ACB0u, 0x3083003Eu}, {0x4ACB4u, 0x00031040u}, {0x4ACB8u, 0x00431021u}, {0x4ACBCu, 0x00021040u}, {0x4ACC0u, 0x00A22821u}, {0x4ACC4u, 0x00061442u}, {0x4ACC8u, 0x3084FF00u}, {0x4ACCCu, 0xA4A20000u}, {0x4ACD0u, 0x24021D00u}, {0x4ACD4u, 0x10820004u}, {0x4ACD8u, 0x24A50002u}, {0x4ACDCu, 0x00061042u}, {0x4ACE0u, 0x3042FFF8u}, {0x4ACE4u, 0xA4A20000u}, {0x4ACE8u, 0x03E00008u}, {0x4ACECu, 0x00000000u}};
    constexpr GuestWord kLibsdGetAddrSignature[] = {
        {0x4ACF0u, 0x3C070001u}, {0x4ACF4u, 0x00041182u}, {0x4ACF8u, 0x304203FCu}, {0x4ACFCu, 0x30830001u}, {0x4AD00u, 0x00031A80u}, {0x4AD08u, 0x00A22821u}, {0x4AD10u, 0x34E7FFFFu}, {0x4AD14u, 0x00A32821u}, {0x4AD18u, 0x3083003Eu}, {0x4AD1Cu, 0x00031040u}, {0x4AD20u, 0x00431021u}, {0x4AD24u, 0x00021040u}, {0x4AD28u, 0x00A22821u}, {0x4AD2Cu, 0x94A20000u}, {0x4AD30u, 0x3084FF00u}, {0x4AD34u, 0x00023440u}, {0x4AD38u, 0x24021D00u}, {0x4AD3Cu, 0x10820012u}, {0x4AD40u, 0x00000000u}, {0x4AD44u, 0x94A20002u}, {0x4AD48u, 0x00000000u}, {0x4AD4Cu, 0x00023840u}, {0x4AD50u, 0x24022100u}, {0x4AD54u, 0x10820003u}, {0x4AD58u, 0x24022200u}, {0x4AD5Cu, 0x1482000Au}, {0x4AD60u, 0x00000000u}, {0x4AD64u, 0x94A20000u}, {0x4AD68u, 0x94A30002u}, {0x4AD6Cu, 0x00021440u}, {0x4AD70u, 0x14C20003u}, {0x4AD74u, 0x00031840u}, {0x4AD78u, 0x14E30003u}, {0x4AD7Cu, 0x00000000u}, {0x4AD80u, 0x00403021u}, {0x4AD84u, 0x00603821u}, {0x4AD88u, 0x03E00008u}, {0x4AD8Cu, 0x00C71025u}};
    constexpr LibsdRoutineInfo kLibsdRoutines[] = {
        {LibsdRoutine::SetParam, 0x4AB60u, 0x4AB9Cu, 0x4ABA4u, kLibsdSetParamSignature, std::size(kLibsdSetParamSignature)},
        {LibsdRoutine::GetParam, 0x4ABBCu, 0x4ABF8u, 0x4AC00u, kLibsdGetParamSignature, std::size(kLibsdGetParamSignature)},
        {LibsdRoutine::SetAddr, 0x4AC8Cu, 0x4AC9Cu, 0x4ACA4u, kLibsdSetAddrSignature, std::size(kLibsdSetAddrSignature)},
        {LibsdRoutine::GetAddr, 0x4ACF0u, 0x4AD04u, 0x4AD0Cu, kLibsdGetAddrSignature, std::size(kLibsdGetAddrSignature)},
    };

    // The routine at a guest address (None unless every signature word matches and the relocated
    // pair is still a lui/lw of the expected registers); table = the register table pointer array.
    inline LibsdRoutine libsdRoutineAt(const uint8_t *ram, uint32_t address, uint32_t &table, uint32_t &high)
    {
        const auto word = [ram](uint32_t at)
        {
            uint32_t value;
            std::memcpy(&value, ram + (at & 0x1FFFFFu), sizeof(value));
            return value;
        };
        for (const LibsdRoutineInfo &info : kLibsdRoutines)
        {
            if ((address & 0x1FFFFFu) != info.address)
                continue;
            for (size_t i = 0; i < info.signatureWords; ++i)
                if (word(info.signature[i].address) != info.signature[i].value)
                    return LibsdRoutine::None;
            const uint32_t lui = word(info.luiAddress);
            const uint32_t lw = word(info.lwAddress);
            if ((lui & 0xFFE00000u) != 0x3C000000u || (lw & 0xFC000000u) != 0x8C000000u)
                return LibsdRoutine::None;
            high = (lui & 0xFFFFu) << 16;
            table = high + static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(lw & 0xFFFFu)));
            return info.routine;
        }
        return LibsdRoutine::None;
    }

    // The four libsd routines above, generic over the machine they run on. Regs has gpr[32], hi
    // and lo; Bus has lw(address) for RAM and io16(address, index) / io16(address, value, index)
    // for the routine's one register access per half word, index = how many instructions of the
    // caller's sequence (base + the routine's own) ran before it, i.e. the IOP cycle it happens
    // at relative to the caller's start. Returns the instructions the guest routine executes.
    template <class Regs, class Bus>
    uint32_t libsdRun(LibsdRoutine routine, Regs &c, Bus &bus, uint32_t table, uint32_t high, uint32_t base)
    {
        auto &r = c.gpr;
        uint32_t a0 = r[4];
        const auto stride = [&](uint32_t core)
        {
            // v1 = 0x400 - 984 * (a0 & 0x80 != 0); hi:lo = core * v1
            const uint32_t f = (a0 & 0x80u) ? 1u : 0u;
            r[2] = ((((f << 5) - f) << 2) - f) << 3;
            r[3] = 0x400u - r[2];
            const int64_t product = static_cast<int64_t>(static_cast<int32_t>(core)) * static_cast<int32_t>(r[3]);
            c.lo = static_cast<uint32_t>(product);
            c.hi = static_cast<uint32_t>(static_cast<uint64_t>(product) >> 32);
        };
        switch (routine)
        {
        case LibsdRoutine::SetParam:
            r[6] = a0 & 1u;
            stride(r[6]);
            r[2] = (a0 >> 6) & 0x3FCu;
            r[4] = (a0 & 0x3Eu) << 3;
            r[1] = high + r[2]; // at: the lui's half + index, as in the guest
            r[2] = bus.lw(table + r[2]);
            r[7] = c.lo;
            r[2] = r[2] + r[7] + r[4];
            bus.io16(r[2], static_cast<uint16_t>(r[5]), base + 22u);
            return 23u;
        case LibsdRoutine::GetParam:
            r[5] = a0 & 1u;
            stride(r[5]);
            r[2] = (a0 >> 6) & 0x3FCu;
            r[4] = (a0 & 0x3Eu) << 3;
            r[1] = high + r[2];
            r[2] = bus.lw(table + r[2]);
            r[6] = c.lo;
            r[2] += r[6];
            r[4] += r[2];
            r[2] = bus.io16(r[4], base + 21u);
            return 24u;
        case LibsdRoutine::SetAddr:
        {
            r[6] = r[5];
            r[2] = (a0 >> 6) & 0x3FCu;
            r[3] = a0 & 1u;
            r[5] = bus.lw(table + r[2]);
            r[3] <<= 10;
            r[5] += r[3];
            r[3] = a0 & 0x3Eu;
            r[2] = ((r[3] << 1) + r[3]) << 1;
            r[5] += r[2];
            r[2] = r[6] >> 17;
            r[4] = a0 & 0xFF00u;
            bus.io16(r[5], static_cast<uint16_t>(r[2]), base + 16u);
            r[2] = 0x1D00u;
            const uint32_t reg = r[5];
            r[5] += 2u;
            if (r[4] == 0x1D00u)
                return 22u;
            r[2] = (r[6] >> 1) & 0xFFF8u;
            bus.io16(reg + 2u, static_cast<uint16_t>(r[2]), base + 22u);
            return 25u;
        }
        case LibsdRoutine::GetAddr:
        {
            r[7] = 0x1FFFFu;
            r[2] = (a0 >> 6) & 0x3FCu;
            r[3] = (a0 & 1u) << 10;
            r[5] = bus.lw(table + r[2]) + r[3];
            r[3] = a0 & 0x3Eu;
            r[2] = ((r[3] << 1) + r[3]) << 1;
            r[5] += r[2];
            r[2] = bus.io16(r[5], base + 15u);
            r[4] = a0 & 0xFF00u;
            r[6] = r[2] << 17;
            uint32_t count = 23u;
            if (r[4] != 0x1D00u)
            {
                r[2] = bus.io16(r[5] + 2u, base + 21u);
                r[7] = r[2] << 1;
                uint32_t reread = 0; // index of the second read (0: none)
                if (r[4] == 0x2100u)
                    reread = 27u;
                else if (r[4] == 0x2200u)
                    reread = 29u;
                else
                    count = 31u;
                if (reread != 0u)
                {
                    const uint32_t first = bus.io16(r[5], base + reread) << 17;
                    const uint32_t second = bus.io16(r[5] + 2u, base + reread + 1u) << 1;
                    r[2] = first;
                    r[3] = second;
                    if (r[6] != first || r[7] != second)
                    {
                        if (r[6] != first)
                        {
                            r[6] = first;
                            r[7] = second;
                        }
                        count = reread + 9u;
                    }
                    else
                        count = reread + 11u;
                }
            }
            r[2] = r[6] | r[7];
            return count;
        }
        case LibsdRoutine::None:
            break;
        }
        return 0u;
    }

    // NBA Street V3's EA sound driver (snddrv.irx at 0x4CF00): the per-voice body of its update
    // (0x55738-0x55A68, 48 voices a call; ~half the IOP's time in a match). For voice s3 it
    // compares the wanted state (record at s0, 8 bytes: start address/flags, pitch, volume L/R)
    // with the shadow of what the SPU2 has (s1), writes what changed through libsd
    // (sceSdSetParam/GetParam/SetAddr/GetAddr), accumulates key-on (0x10/0x14(sp)) and key-off
    // (s6/s7) bits, and reads the voice's NAX back. Iterations whose volume byte changed (or
    // flagged in fp) call the driver's own 0x54F88: those are left to the interpreter.
    constexpr uint32_t kEaVoiceLoopAddress = 0x00055738u;
    constexpr uint32_t kEaVoiceLoopExit = 0x00055A6Cu;
    constexpr uint32_t kEaVoiceLoopEnd = 0x00055A6Cu; // signature: [address, end)
    // The libsd import stubs it calls (jr ra; addiu zero, zero, export).
    constexpr uint32_t kEaVoiceStubs[4] = {0x000575FCu, 0x00057604u, 0x00057614u, 0x0005761Cu};
    constexpr LibsdRoutine kEaVoiceStubRoutines[4] = {LibsdRoutine::SetParam, LibsdRoutine::GetParam, LibsdRoutine::SetAddr, LibsdRoutine::GetAddr};
    constexpr uint32_t kEaVoiceStubExports[4] = {5u, 6u, 9u, 10u};
    constexpr uint32_t kEaVoiceShadow = 0x0005DDB8u; // + 0x20(sp): the SPU2-side copy of each voice
    constexpr uint32_t kEaVoiceState = 0x0005E038u;  // + 0x20(sp) + 0x3C: last record word written
    // Every word of the loop as relocated at 0x4CF00 (jal/j targets included).
    constexpr uint32_t kEaVoiceLoopWords[] = {
        0x3C022AAAu, 0x3442AAABu, 0x02620018u, 0x0000A021u, 0x00131FC3u, 0x3C050006u, 0x8FA60020u, 0x00001010u,
        0x00021083u, 0x00431023u, 0x00022040u, 0x00822021u, 0x000420C0u, 0x02642023u, 0x00042040u, 0x2A630018u,
        0x38630001u, 0x24A2DDB8u, 0x00C28821u, 0x96050004u, 0x96220004u, 0x00000000u, 0x10A20007u, 0x00839025u,
        0x36440200u, 0x0C015D7Fu, 0x3084FFFFu, 0x96020004u, 0x00000000u, 0xA6220004u, 0x82030006u, 0x82220006u,
        0x00000000u, 0x14620005u, 0x00000000u, 0x93C2FFFFu, 0x00000000u, 0x10400005u, 0x00000000u, 0x02002021u,
        0x02602821u, 0x0C0153E2u, 0x00003021u, 0x82030007u, 0x82220007u, 0x00000000u, 0x14620005u, 0x02002021u,
        0x93C20000u, 0x00000000u, 0x10400004u, 0x00000000u, 0x02602821u, 0x0C0153E2u, 0x24060001u, 0x8E050000u,
        0x8E220000u, 0x00000000u, 0x10A20072u, 0x3C02007Fu, 0x3442FFFFu, 0x00A21024u, 0x1040005Du, 0xAFA20018u,
        0x36440500u, 0x0C015D81u, 0x3084FFFFu, 0x14400046u, 0x36442040u, 0x8FA50018u, 0x0C015D85u, 0x3084FFFFu,
        0x36442140u, 0x3084FFFFu, 0x0C015D85u, 0x24055000u, 0x36440300u, 0x3084FFFFu, 0x0C015D7Fu, 0x2405000Fu,
        0x36440400u, 0x3084FFFFu, 0x0C015D7Fu, 0x24050005u, 0x82030006u, 0x00000000u, 0x04600005u, 0x3244FFFFu,
        0x000311C0u, 0x00431021u, 0x0801562Cu, 0x3045FFFFu, 0x000311C0u, 0x30457F80u, 0x0C015D7Fu, 0x00000000u,
        0x92020006u, 0x36430100u, 0xA3C0FFFFu, 0xA2220006u, 0x82050007u, 0x00000000u, 0x04A00005u, 0x3064FFFFu,
        0x000511C0u, 0x00451021u, 0x0801563Cu, 0x3045FFFFu, 0x000511C0u, 0x30457F80u, 0x0C015D7Fu, 0x24140001u,
        0x24050000u, 0x24040001u, 0x00133680u, 0x04C10004u, 0x00000000u, 0x02641804u, 0x10000007u, 0x00001021u,
        0x10C00004u, 0x02651804u, 0x00133023u, 0x00C43006u, 0x00661825u, 0x02641004u, 0x8FA60010u, 0x8FA70014u,
        0x92040007u, 0x00C23025u, 0x00E33825u, 0xAFA60010u, 0xAFA70014u, 0xA3C00000u, 0xA2240007u, 0x8E020000u,
        0x0801567Bu, 0xAE220000u, 0x24070000u, 0x24060001u, 0x00132680u, 0x04810004u, 0x00000000u, 0x02661804u,
        0x10000007u, 0x00001021u, 0x10800004u, 0x02671804u, 0x00132023u, 0x00862006u, 0x00641825u, 0x02661004u,
        0x02C2B025u, 0x02E3B825u, 0x0801567Bu, 0x24140001u, 0x24070000u, 0x24060001u, 0x00132680u, 0x04810004u,
        0x00000000u, 0x02661804u, 0x10000007u, 0x00001021u, 0x10800004u, 0x02671804u, 0x00132023u, 0x00862006u,
        0x00641825u, 0x02661004u, 0x02C2B025u, 0x02E3B825u, 0xAE250000u, 0x36442240u, 0x3084FFFFu, 0x3C070006u,
        0x24E7E038u, 0x8FA50020u, 0x8E030000u, 0x00E51021u, 0x0C015D87u, 0xAC43003Cu, 0x8FA6001Cu, 0x12800004u,
        0xACC20000u, 0x8FA70018u, 0x08015690u, 0xACC70000u, 0x2C425040u, 0x10400004u, 0x00000000u, 0x8FA2001Cu,
        0x00000000u, 0xAC400000u, 0x27DE0002u, 0x26100008u, 0x26730001u, 0x2A620030u, 0x8FA3001Cu, 0x8FA40020u,
        0x24630008u, 0x24840008u, 0xAFA3001Cu, 0x1440FF34u, 0xAFA40020u};
    static_assert(std::size(kEaVoiceLoopWords) == (kEaVoiceLoopEnd - kEaVoiceLoopAddress) / 4u);

    inline bool eaVoiceLoopMatches(const uint8_t *ram)
    {
        return std::memcmp(ram + kEaVoiceLoopAddress, kEaVoiceLoopWords, sizeof(kEaVoiceLoopWords)) == 0;
    }

    struct EaVoiceLibsd
    {
        uint32_t table[4]; // per kEaVoiceStubRoutines entry: libsd's register table and lui half
        uint32_t high[4];
    };

    // True when the iteration at the loop head calls the driver's 0x54F88 (left to the guest).
    template <class Regs, class Bus>
    bool eaVoiceCallsDriver(const Regs &c, Bus &bus)
    {
        const uint32_t s0 = c.gpr[16], fp = c.gpr[30];
        const uint32_t s1 = bus.lw(c.gpr[29] + 0x20u) + kEaVoiceShadow;
        const auto s8 = [&](uint32_t address) { return static_cast<int8_t>(bus.lbu(address)); };
        return s8(s0 + 6u) != s8(s1 + 6u) || bus.lbu(fp - 1u) != 0u || s8(s0 + 7u) != s8(s1 + 7u) || bus.lbu(fp) != 0u;
    }

    // One iteration from the loop head, with the guest's exact effects on registers (pc ends at
    // the next head or kEaVoiceLoopExit), memory and SPU2 (Bus::io16 index = cycle offset from the
    // head). Bus also has lbu/lhu/sb/sh/sw. Returns the instructions the interpreter executes, 0
    // (nothing done) if the iteration calls the driver.
    template <class Regs, class Bus>
    uint32_t eaVoiceIteration(Regs &c, Bus &bus, const EaVoiceLibsd &libsd)
    {
        if (eaVoiceCallsDriver(c, bus))
            return 0u;
        enum : uint32_t { v0 = 2, v1 = 3, a0 = 4, a1 = 5, a2 = 6, a3 = 7, s0 = 16, s1 = 17, s2 = 18, s3 = 19, s4 = 20, s6 = 22, s7 = 23, sp = 29, fp = 30, ra = 31 };
        auto &r = c.gpr;
        uint32_t n = 0;
        const auto call = [&](int which, uint32_t returnAddress, uint32_t before)
        {
            // jal + delay slot + the stub's own instruction, then the routine
            r[ra] = returnAddress;
            n += before;
            n += libsdRun(kEaVoiceStubRoutines[which], c, bus, libsd.table[which], libsd.high[which], n);
        };
        const auto sext8 = [](uint32_t value) { return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(value))); };
        // v1:v0 = 1 << s3 as a 64-bit mask; one, zero and shift are the registers the guest uses
        const auto bit64 = [&](uint32_t one, uint32_t zero, uint32_t shift)
        {
            r[zero] = 0u;
            r[one] = 1u;
            r[shift] = r[s3] << 26;
            n += 5u;
            const uint32_t k = r[s3] & 31u;
            if (static_cast<int32_t>(r[shift]) < 0)
            {
                r[v1] = r[one] << k;
                r[v0] = 0u;
                n += 3u;
                return;
            }
            r[v1] = r[zero] << k;
            n += 2u;
            if (r[shift] != 0u)
            {
                r[shift] = 0u - r[s3];
                r[shift] = r[one] >> (r[shift] & 31u);
                r[v1] |= r[shift];
                n += 3u;
            }
            r[v0] = r[one] << k;
            n += 1u;
        };

        // 0x55738: s2 = SPU2 voice number ((s3 % 24) << 1 | core), s1 = shadow entry
        r[v0] = 0x2AAAAAABu;
        const int64_t product = static_cast<int64_t>(static_cast<int32_t>(r[s3])) * 0x2AAAAAABll;
        c.lo = static_cast<uint32_t>(product);
        c.hi = static_cast<uint32_t>(static_cast<uint64_t>(product) >> 32);
        r[s4] = 0u;
        r[v1] = static_cast<uint32_t>(static_cast<int32_t>(r[s3]) >> 31);
        r[a1] = 0x00060000u;
        r[a2] = bus.lw(r[sp] + 0x20u);
        r[v0] = static_cast<uint32_t>(static_cast<int32_t>(c.hi) >> 2) - r[v1];
        r[a0] = ((r[v0] << 1) + r[v0]) << 3;
        r[a0] = (r[s3] - r[a0]) << 1;
        r[v1] = (static_cast<int32_t>(r[s3]) < 24 ? 1u : 0u) ^ 1u;
        r[v0] = kEaVoiceShadow;
        r[s1] = r[a2] + r[v0];
        r[a1] = bus.lhu(r[s0] + 4u);
        r[v0] = bus.lhu(r[s1] + 4u);
        r[s2] = r[a0] | r[v1];
        n = 24u;
        if (r[a1] != r[v0])
        {
            // 0x55798: pitch
            r[a0] = (r[s2] | 0x200u) & 0xFFFFu;
            call(0, 0x000557A4u, 4u);
            r[v0] = bus.lhu(r[s0] + 4u);
            bus.sh(r[s1] + 4u, static_cast<uint16_t>(r[v0]));
            n += 3u;
        }
        // 0x557B0 / 0x557E4: volume bytes unchanged and not flagged (else: eaVoiceCallsDriver)
        r[v1] = sext8(bus.lbu(r[s0] + 7u));
        r[v0] = sext8(bus.lbu(r[s1] + 7u));
        r[a0] = r[s0];
        r[v0] = bus.lbu(r[fp]);
        n += 18u;
        // 0x55814: start address / key state
        r[a1] = bus.lw(r[s0]);
        const bool same = r[a1] == bus.lw(r[s1]);
        r[v0] = 0x007F0000u;
        n += 5u;
        if (!same)
        {
            r[v0] = r[a1] & 0x007FFFFFu;
            bus.sw(r[sp] + 0x18u, r[v0]);
            n += 4u;
            if (r[v0] != 0u)
            {
                // 0x55838: ENVX
                r[a0] = (r[s2] | 0x500u) & 0xFFFFu;
                call(1, 0x00055844u, 4u);
                const bool sounding = r[v0] != 0u;
                r[a0] = r[s2] | 0x2040u;
                n += 2u;
                if (!sounding)
                {
                    // 0x5584C: new sample: SSA, LSA = 0x5000, ADSR 0x000F/0x0005, volumes; key on
                    r[a1] = bus.lw(r[sp] + 0x18u);
                    r[a0] &= 0xFFFFu;
                    call(2, 0x00055858u, 4u);
                    r[a0] = (r[s2] | 0x2140u) & 0xFFFFu;
                    r[a1] = 0x5000u;
                    call(2, 0x00055868u, 5u);
                    r[a0] = (r[s2] | 0x300u) & 0xFFFFu;
                    r[a1] = 0xFu;
                    call(0, 0x00055878u, 5u);
                    r[a0] = (r[s2] | 0x400u) & 0xFFFFu;
                    r[a1] = 5u;
                    call(0, 0x00055888u, 5u);
                    const auto volume = [&](uint32_t reg)
                    {
                        // 0x55888 / 0x558C8: byte (signed) -> volume register value
                        if (static_cast<int32_t>(r[reg]) >= 0)
                        {
                            r[v0] = (r[reg] << 7) + r[reg];
                            r[a1] = r[v0] & 0xFFFFu;
                            n += 4u;
                        }
                        else
                        {
                            r[v0] = r[reg] << 7;
                            r[a1] = r[v0] & 0x7F80u;
                            n += 2u;
                        }
                    };
                    r[v1] = sext8(bus.lbu(r[s0] + 6u));
                    r[a0] = r[s2] & 0xFFFFu;
                    n += 4u;
                    volume(v1);
                    call(0, 0x000558B8u, 3u);
                    r[v0] = bus.lbu(r[s0] + 6u);
                    r[v1] = r[s2] | 0x100u;
                    bus.sb(r[fp] - 1u, 0u);
                    bus.sb(r[s1] + 6u, static_cast<uint8_t>(r[v0]));
                    r[a1] = sext8(bus.lbu(r[s0] + 7u));
                    r[a0] = r[v1] & 0xFFFFu;
                    n += 8u;
                    volume(a1);
                    r[s4] = 1u;
                    call(0, 0x000558F8u, 3u);
                    bit64(a0, a1, a2);
                    // 0x55930: key-on mask, shadow updated
                    r[a2] = bus.lw(r[sp] + 0x10u) | r[v0];
                    r[a3] = bus.lw(r[sp] + 0x14u) | r[v1];
                    r[a0] = bus.lbu(r[s0] + 7u);
                    bus.sw(r[sp] + 0x10u, r[a2]);
                    bus.sw(r[sp] + 0x14u, r[a3]);
                    bus.sb(r[fp], 0u);
                    bus.sb(r[s1] + 7u, static_cast<uint8_t>(r[a0]));
                    r[v0] = bus.lw(r[s0]);
                    bus.sw(r[s1], r[v0]);
                    n += 12u;
                }
                else
                {
                    // 0x55960: still sounding: key off first
                    bit64(a2, a3, a0);
                    r[s6] |= r[v0];
                    r[s7] |= r[v1];
                    r[s4] = 1u;
                    n += 4u;
                }
            }
            else
            {
                // 0x559A8: no sample: key off
                bit64(a2, a3, a0);
                r[s6] |= r[v0];
                r[s7] |= r[v1];
                bus.sw(r[s1], r[a1]);
                n += 3u;
            }
        }
        // 0x559EC: NAX read back
        r[a0] = (r[s2] | 0x2240u) & 0xFFFFu;
        r[a3] = kEaVoiceState;
        r[a1] = bus.lw(r[sp] + 0x20u);
        r[v1] = bus.lw(r[s0]);
        r[v0] = r[a3] + r[a1];
        bus.sw(r[v0] + 0x3Cu, r[v1]);
        call(3, 0x00055A10u, 10u);
        r[a2] = bus.lw(r[sp] + 0x1Cu);
        bus.sw(r[a2], r[v0]);
        n += 3u;
        if (r[s4] != 0u)
        {
            r[a3] = bus.lw(r[sp] + 0x18u);
            bus.sw(r[a2], r[a3]);
            n += 3u;
        }
        else
        {
            r[v0] = r[v0] < 0x5040u ? 1u : 0u;
            n += 3u;
            if (r[v0] != 0u)
            {
                r[v0] = bus.lw(r[sp] + 0x1Cu);
                bus.sw(r[v0], 0u);
                n += 3u;
            }
        }
        // 0x55A40: next voice
        r[fp] += 2u;
        r[s0] += 8u;
        r[s3] += 1u;
        r[v0] = static_cast<int32_t>(r[s3]) < 48 ? 1u : 0u;
        r[v1] = bus.lw(r[sp] + 0x1Cu) + 8u;
        r[a0] = bus.lw(r[sp] + 0x20u) + 8u;
        bus.sw(r[sp] + 0x1Cu, r[v1]);
        bus.sw(r[sp] + 0x20u, r[a0]);
        n += 11u;
        c.pc = r[v0] ? kEaVoiceLoopAddress : kEaVoiceLoopExit;
        return n;
    }
}
