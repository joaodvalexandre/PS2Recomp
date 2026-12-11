#include "MiniTest.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/types.h"
#include "ps2_runtime_macros.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

using namespace ps2recomp;

namespace
{
    constexpr uint32_t kPlusMax = 0x7FFFFFFFu;
    constexpr uint32_t kMinusMax = 0xFFFFFFFFu;
    // 2^128: the host's +Inf pattern, an ordinary number on the PS2.
    constexpr uint32_t kTwoPow128 = 0x7F800000u;

    uint32_t bitsOf(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, sizeof(b));
        return b;
    }

    float floatOf(uint32_t b)
    {
        float f;
        std::memcpy(&f, &b, sizeof(f));
        return f;
    }

    Instruction makeCop1S(uint32_t function, uint8_t fd, uint8_t fs, uint8_t ft)
    {
        Instruction inst{};
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_S;
        inst.rt = ft;
        inst.rd = fs;
        inst.sa = fd;
        inst.function = function;
        return inst;
    }

    uint32_t laneBits(__m128 v, int lane)
    {
        float lanes[4];
        _mm_storeu_ps(lanes, v);
        return bitsOf(lanes[lane]);
    }

    struct HardwareVector
    {
        const char *op;
        uint32_t fs;
        uint32_t ft;
        uint32_t result;
        // 0: must match exactly.
        // 1: the hardware does not round to nearest (ADD.S and MUL.S drop the low bits, the divide unit has its
        //    own rule); rounding is not emulated, so the row differs in the last mantissa bit.
        // 2: an ADD.S/SUB.S/MUL.S operand has exponent 0 and a non-zero mantissa. The hardware reads it as
        //    zero; the fast path does not look for it. Not checked.
        int known;
    };

    const HardwareVector kHardwareVectors[] = {
#include "ps2_float_hw_vectors.inc"
    };

    uint32_t runHardwareOp(const HardwareVector &v)
    {
        const float fs = floatOf(v.fs);
        const float ft = floatOf(v.ft);
        const std::string op = v.op;
        if (op == "add")
            return bitsOf(FPU_ADD_S(fs, ft));
        if (op == "sub")
            return bitsOf(FPU_SUB_S(fs, ft));
        if (op == "mul")
            return bitsOf(FPU_MUL_S(fs, ft));
        if (op == "div")
            return bitsOf(FPU_DIV_S(fs, ft));
        if (op == "sqrt")
            return bitsOf(FPU_SQRT_S(fs));
        return bitsOf(FPU_RSQRT_S(fs, ft));
    }

    std::string describe(const HardwareVector &v, uint32_t got)
    {
        char text[160];
        std::snprintf(text, sizeof(text), "%s %08x, %08x: PS2 gives %08x, got %08x", v.op, v.fs, v.ft, v.result, got);
        return text;
    }
}

void register_ps2_float_semantics_tests()
{
    MiniTest::Case("PS2FloatSemantics", [](TestCase &tc)
    {
        tc.Run("FPU results match the PS2 hardware results from ps2autotests", [](TestCase &t)
        {
            for (const HardwareVector &v : kHardwareVectors)
            {
                if (v.known == 2)
                    continue;
                const uint32_t got = runHardwareOp(v);
                if (v.known == 1)
                {
                    const uint32_t distance = got > v.result ? got - v.result : v.result - got;
                    t.IsTrue(distance == 1u, describe(v, got));
                }
                else
                {
                    t.Equals(got, v.result, describe(v, got));
                }
            }
        });

        // MKSM: CVT.W.S truncates toward zero and saturates beyond 2^31, as on the EE.
        tc.Run("CVT.W.S truncates toward zero and saturates", [](TestCase &t)
        {
            t.Equals(FPU_CVT_W_S(2.7f), 2, "2.7 truncates to 2");
            t.Equals(FPU_CVT_W_S(-2.7f), -2, "-2.7 truncates to -2");
            t.Equals(FPU_CVT_W_S(2.5f), 2, "2.5 truncates to 2 (no rounding to nearest)");
            t.Equals(FPU_CVT_W_S(-0.5f), 0, "-0.5 truncates to 0");
            t.Equals(FPU_CVT_W_S(2147483520.0f), 2147483520, "the largest float below 2^31 converts exactly");
            t.Equals(FPU_CVT_W_S(1.0e10f), 0x7FFFFFFF, "positive overflow saturates");
            t.Equals(FPU_CVT_W_S(-1.0e10f), static_cast<int32_t>(0x80000000u), "negative overflow saturates");
        });

        // MKSM: lane semantics of the MMI exchanges, rotation, absolute values and PHMADH.
        tc.Run("MMI exchange, rotate, absolute value and PHMADH lanes match the EE", [](TestCase &t)
        {
            alignas(16) int32_t w[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(w), PS2_PEXEW(_mm_setr_epi32(10, 11, 12, 13)));
            t.IsTrue(w[0] == 12 && w[1] == 11 && w[2] == 10 && w[3] == 13, "PEXEW exchanges words 0 and 2");
            _mm_store_si128(reinterpret_cast<__m128i *>(w), PS2_PROT3W(_mm_setr_epi32(10, 11, 12, 13)));
            t.IsTrue(w[0] == 11 && w[1] == 12 && w[2] == 10 && w[3] == 13, "PROT3W rotates the low three words");

            alignas(16) int16_t h[8];
            _mm_store_si128(reinterpret_cast<__m128i *>(h), PS2_PEXEH(_mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7)));
            t.IsTrue(h[0] == 2 && h[1] == 1 && h[2] == 0 && h[3] == 3 && h[4] == 6 && h[5] == 5 && h[6] == 4 && h[7] == 7,
                     "PEXEH exchanges halfwords 0 and 2 of each doubleword");

            _mm_store_si128(reinterpret_cast<__m128i *>(w),
                            PS2_PABSW(_mm_setr_epi32(-5, static_cast<int32_t>(0x80000000u), 7, 0)));
            t.IsTrue(w[0] == 5 && w[1] == 0x7FFFFFFF && w[2] == 7 && w[3] == 0, "PABSW saturates 0x80000000");
            _mm_store_si128(reinterpret_cast<__m128i *>(h),
                            PS2_PABSH(_mm_setr_epi16(-5, static_cast<int16_t>(0x8000), 7, 0, -1, 1, 0, -32767)));
            t.IsTrue(h[0] == 5 && h[1] == 0x7FFF && h[2] == 7 && h[4] == 1 && h[7] == 32767, "PABSH saturates 0x8000");

            uint64_t lo = 0, hi = 0, lo1 = 0, hi1 = 0;
            _mm_store_si128(reinterpret_cast<__m128i *>(w),
                            ps2_phmadh(_mm_setr_epi16(1, 2, 3, 4, 5, 6, 7, 8),
                                       _mm_setr_epi16(10, 20, 30, 40, -1, -1, 32767, 2), lo, hi, lo1, hi1));
            t.IsTrue(w[0] == 50 && w[1] == 250 && w[2] == -11 && w[3] == 229385, "PHMADH sums the halfword pair products");
            t.Equals(lo, 50ull | (40ull << 32), "LO word 0 = sum 0, word 1 = odd product 0");
            t.Equals(hi, 250ull | (160ull << 32), "HI word 0 = sum 1, word 1 = odd product 1");
            t.Equals(lo1, static_cast<uint64_t>(static_cast<uint32_t>(-11)) | (static_cast<uint64_t>(static_cast<uint32_t>(-6)) << 32),
                     "LO word 2 = sum 2, word 3 = odd product 2");
            t.Equals(hi1, 229385ull | (16ull << 32), "HI word 2 = sum 3, word 3 = odd product 3");
        });

        tc.Run("exponent 255 is an ordinary exponent, not Inf or NaN", [](TestCase &t)
        {
            const float twoPow128 = floatOf(kTwoPow128);
            t.Equals(bitsOf(FPU_ADD_S(twoPow128, 0.0f)), kTwoPow128, "2^128 + 0 should stay 2^128");
            t.Equals(bitsOf(FPU_MUL_S(twoPow128, 0.5f)), 0x7F000000u, "2^128 * 0.5 should be 2^127");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x7F000000u), 2.0f)), kTwoPow128, "2^127 * 2 should be 2^128, not saturated");
            t.Equals(bitsOf(FPU_ADD_S(floatOf(0x7F000000u), floatOf(0x7F000000u))), kTwoPow128, "2^127 + 2^127 should be 2^128");
            t.Equals(bitsOf(FPU_SUB_S(floatOf(0x7FC00000u), twoPow128)), 0x7F000000u, "1.5*2^128 - 2^128 should be 2^127");
            t.Equals(bitsOf(FPU_DIV_S(floatOf(0x7FC00000u), 3.0f)), 0x7F000000u, "1.5*2^128 / 3 should be 2^127");
            t.Equals(bitsOf(FPU_SQRT_S(twoPow128)), 0x5F800000u, "sqrt(2^128) should be 2^64");
        });

        tc.Run("FPU results saturate at 0x7FFFFFFF and flush below 2^-126", [](TestCase &t)
        {
            const float maxf = floatOf(kPlusMax);
            const float minf = floatOf(kMinusMax);
            t.Equals(bitsOf(FPU_ADD_S(maxf, maxf)), kPlusMax, "max + max should saturate to +max");
            t.Equals(bitsOf(FPU_ADD_S(minf, minf)), kMinusMax, "-max + -max should saturate to -max");
            t.Equals(bitsOf(FPU_SUB_S(maxf, minf)), kPlusMax, "max - (-max) should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, 2.0f)), kPlusMax, "max * 2 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, -2.0f)), kMinusMax, "max * -2 should saturate to -max");
            t.Equals(bitsOf(FPU_DIV_S(maxf, 0.5f)), kPlusMax, "max / 0.5 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00800000u), 0.5f)), 0x00000000u, "2^-126 * 0.5 should flush to +0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x80800000u), 0.5f)), 0x80000000u, "-2^-126 * 0.5 should flush to -0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00000001u), 1.0f)), 0x00000000u, "a result with exponent 0 should flush to +0");
            t.Equals(bitsOf(FPU_ADD_S(1.0f, 2.0f)), bitsOf(3.0f), "ordinary addition should be unchanged");
            t.Equals(bitsOf(FPU_MUL_S(1.5f, 4.0f)), bitsOf(6.0f), "ordinary multiplication should be unchanged");
        });

        tc.Run("FPU DIV.S by zero gives +-max with the sign of fs xor ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_DIV_S(1.0f, 0.0f)), kPlusMax, "1/+0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, 0.0f)), kMinusMax, "-1/+0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, -0.0f)), kMinusMax, "1/-0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, -0.0f)), kPlusMax, "-1/-0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(0.0f, 0.0f)), kPlusMax, "0/0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, floatOf(0x00000001u))), kPlusMax, "an exponent-0 divisor should count as zero");
            t.Equals(bitsOf(FPU_DIV_S(6.0f, 3.0f)), bitsOf(2.0f), "ordinary division should be unchanged");
        });

        tc.Run("FPU RSQRT.S computes fs / sqrt(|ft|) and takes the sign of fs alone on a zero ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_RSQRT_S(4.0f, 16.0f)), bitsOf(1.0f), "4 / sqrt(16) should be 1");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, 4.0f)), bitsOf(0.5f), "1 / sqrt(4) should be 0.5");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, -4.0f)), bitsOf(0.5f), "the sign of the radicand should be ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, 0.0f)), kPlusMax, "x / sqrt(+0) should be +max");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, -0.0f)), kPlusMax, "x / sqrt(-0) should be +max: the sign of ft is ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, 0.0f)), kMinusMax, "-x / sqrt(+0) should be -max");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, -0.0f)), kMinusMax, "-x / sqrt(-0) should be -max");
        });

        tc.Run("FPU SQRT.S takes the square root of the magnitude", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_SQRT_S(16.0f)), bitsOf(4.0f), "sqrt(16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-16.0f)), bitsOf(4.0f), "sqrt(-16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-0.0f)), bitsOf(0.0f), "sqrt(-0) should be +0");
        });

        tc.Run("VU vector ADD/SUB/MUL follow the same rules in every lane", [](TestCase &t)
        {
            // _mm_set_ps lists lanes 3..0
            const __m128 a = _mm_set_ps(1.0f, floatOf(kTwoPow128), floatOf(kMinusMax), floatOf(kPlusMax));
            const __m128 b = _mm_set_ps(2.0f, 1.0f, floatOf(kMinusMax), floatOf(kPlusMax));

            const __m128 sum = PS2_VADD(a, b);
            t.Equals(laneBits(sum, 0), kPlusMax, "lane 0: max + max should saturate to +max");
            t.Equals(laneBits(sum, 1), kMinusMax, "lane 1: -max + -max should saturate to -max");
            t.Equals(laneBits(sum, 2), kTwoPow128, "lane 2: 2^128 + 1 should stay 2^128");
            t.Equals(laneBits(sum, 3), bitsOf(3.0f), "lane 3: 1 + 2 should be 3");

            const __m128 diff = PS2_VSUB(a, b);
            t.Equals(laneBits(diff, 0), bitsOf(0.0f), "lane 0: max - max should be 0");
            t.Equals(laneBits(diff, 2), kTwoPow128, "lane 2: 2^128 - 1 should stay 2^128");
            t.Equals(laneBits(diff, 3), bitsOf(-1.0f), "lane 3: 1 - 2 should be -1");

            const __m128 prod = PS2_VMUL(a, b);
            t.Equals(laneBits(prod, 0), kPlusMax, "lane 0: max * max should saturate to +max");
            t.Equals(laneBits(prod, 1), kPlusMax, "lane 1: -max * -max should saturate to +max");
            t.Equals(laneBits(prod, 2), kTwoPow128, "lane 2: 2^128 * 1 should stay 2^128");
            t.Equals(laneBits(prod, 3), bitsOf(2.0f), "lane 3: 1 * 2 should be 2");

            const __m128 tiny = _mm_set_ps(1.0f, floatOf(0x80800000u), floatOf(0x00800000u), 3.0f);
            const __m128 half = _mm_set1_ps(0.5f);
            const __m128 flushed = PS2_VMUL(tiny, half);
            t.Equals(laneBits(flushed, 0), bitsOf(1.5f), "lane 0: 3 * 0.5 should be 1.5");
            t.Equals(laneBits(flushed, 1), 0x00000000u, "lane 1: 2^-126 * 0.5 should flush to +0");
            t.Equals(laneBits(flushed, 2), 0x80000000u, "lane 2: -2^-126 * 0.5 should flush to -0");
            t.Equals(laneBits(flushed, 3), bitsOf(0.5f), "lane 3: 1 * 0.5 should be 0.5");
        });

        // MKSM: the MAC flags of a VU0 macro arithmetic result, as the hardware has them: zero flags in bits 3..0 and
        // sign flags in bits 7..4, x in the upper bit of each group, w in the lower; lanes outside the mask clear.
        tc.Run("VU0 macro MAC and status flags follow the hardware layout", [](TestCase &t)
        {
            const __m128 res = _mm_set_ps(-0.0f, 2.0f, 0.0f, -1.0f); // x = -1, y = 0, z = 2, w = -0
            t.Equals(ps2_vu0_mac_flags(res, 0xFu), 0x95u, "x negative, y zero, w a negative zero");
            t.Equals(ps2_vu0_mac_flags(res, 0xEu), 0x84u, "w outside the mask");
            t.Equals(ps2_vu0_mac_flags(res, 0x2u), 0x00u, "z alone: neither zero nor negative");
            t.Equals(ps2_vu0_mac_flags(res, 0x0u), 0x00u, "no lane");

            // "a <= b" as games test it: (sign | zero) of a - b
            const __m128 a = _mm_set_ps(4.0f, 3.0f, 2.0f, 1.0f);
            const __m128 b = _mm_set_ps(4.0f, 2.0f, 3.0f, 5.0f);
            const uint32_t mac = ps2_vu0_mac_flags(PS2_VSUB(a, b), 0xFu);
            t.Equals(((mac >> 4) | mac) & 0xFu, 0xDu, "x < x', y < y', z > z', w == w'");

            struct
            {
                uint16_t vu0_status;
                uint32_t vu0_mac_flags;
            } ctx{0x0C30u | 0x0040u, 0xFFFFu}; // invalid, division by zero and their sticky bits, sticky zero
            PS2_VU0_FMAC_FLAGS(&ctx, _mm_set_ps(1.0f, 1.0f, 1.0f, -1.0f), 0xFu);
            t.Equals(ctx.vu0_mac_flags, 0x80u, "the MAC flags are replaced");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0C30u | 0x0040u | 0x0002u | 0x0080u,
                     "sign and sticky sign set, zero cleared, the other bits kept");
            PS2_VU0_FMAC_FLAGS(&ctx, _mm_setzero_ps(), 0x8u);
            t.Equals(ctx.vu0_mac_flags, 0x08u, "x zero");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0C30u | 0x0040u | 0x0080u | 0x0001u,
                     "zero set, sign cleared, the sticky bits kept");
        });

        // MKSM: the VU divider in macro mode (PCSX2 _vuDIV, _vuSQRT, _vuRSQRT; the runtime's VU interpreter in micro
        // mode): the largest number for a zero divisor, the root of the magnitude, the D and I flags.
        tc.Run("VU0 macro DIV, SQRT and RSQRT follow the VU divider", [](TestCase &t)
        {
            R5900Context ctx{};
            ctx.vu0_status = 0x0001u; // a zero flag that must survive

            ps2_vu0_div(&ctx, 1.0f, 0.0f);
            t.Equals(bitsOf(ctx.vu0_q), 0x7F7FFFFFu, "1/0 is the largest number");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0821u, "division by zero and its sticky flag");
            ps2_vu0_div(&ctx, -1.0f, 0.0f);
            t.Equals(bitsOf(ctx.vu0_q), 0xFF7FFFFFu, "-1/0 is the largest negative number");
            ps2_vu0_div(&ctx, 0.0f, 0.0f);
            t.Equals(bitsOf(ctx.vu0_q), 0x7F7FFFFFu, "0/0 is the largest number too");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0C11u, "invalid replaces division by zero, both sticky flags stay");
            ps2_vu0_div(&ctx, 1.0f, floatOf(0x00000001u));
            t.Equals(bitsOf(ctx.vu0_q), 0x7F7FFFFFu, "a divisor with exponent 0 is zero");
            ps2_vu0_div(&ctx, 6.0f, 3.0f);
            t.Equals(bitsOf(ctx.vu0_q), bitsOf(2.0f), "6/3");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0C01u, "an ordinary division clears the two flags and keeps the sticky ones");
            ps2_vu0_div(&ctx, floatOf(0x7F000000u), 0.25f);
            t.Equals(bitsOf(ctx.vu0_q), 0x7F7FFFFFu, "an overflowing quotient saturates");

            ctx.vu0_status = 0u;
            ps2_vu0_sqrt(&ctx, -4.0f);
            t.Equals(bitsOf(ctx.vu0_q), bitsOf(2.0f), "the root of the magnitude");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0410u, "a negative radicand is invalid");
            ps2_vu0_sqrt(&ctx, 9.0f);
            t.Equals(bitsOf(ctx.vu0_q), bitsOf(3.0f), "sqrt(9)");

            ctx.vu0_status = 0u;
            ps2_vu0_rsqrt(&ctx, 2.0f, 0.25f);
            t.Equals(bitsOf(ctx.vu0_q), bitsOf(4.0f), "2 / sqrt(0.25): the numerator counts");
            ps2_vu0_rsqrt(&ctx, 1.0f, -4.0f);
            t.Equals(bitsOf(ctx.vu0_q), bitsOf(0.5f), "1 / sqrt(|-4|)");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0410u, "a negative radicand is invalid");
            ps2_vu0_rsqrt(&ctx, -1.0f, 0.0f);
            t.Equals(bitsOf(ctx.vu0_q), 0xFF7FFFFFu, "-1 / sqrt(0) is the largest negative number");
            t.Equals(static_cast<uint32_t>(ctx.vu0_status), 0x0C20u, "division by zero, sticky flags kept");
        });

        // MKSM: MAX and MINI on the bit patterns (PCSX2 fp_max/fp_min; the real comparator, ps2autotests arithmetic:
        // "max 7fffffff, 00000000: 7fffffff", "max 00000000, 80000000: 00000000", "min 00000000, 80000000: 80000000").
        tc.Run("VU MAX and MINI compare sign and magnitude", [](TestCase &t)
        {
            const __m128 a = _mm_set_ps(-1.0f, 0.0f, floatOf(0x7FC00000u), 1.0f);
            const __m128 b = _mm_set_ps(-2.0f, floatOf(0x80000000u), 0.0f, floatOf(0xFFFFFFFFu));
            const __m128 high = ps2_vmax(a, b);
            t.Equals(laneBits(high, 0), bitsOf(1.0f), "max(1, 0xFFFFFFFF): the negative pattern is the smaller");
            t.Equals(laneBits(high, 1), 0x7FC00000u, "max(0x7FC00000, 0): an exponent-255 pattern is a large number");
            t.Equals(laneBits(high, 2), 0x00000000u, "max(+0, -0) is +0");
            t.Equals(laneBits(high, 3), bitsOf(-1.0f), "max(-1, -2)");
            const __m128 low = ps2_vmini(a, b);
            t.Equals(laneBits(low, 0), 0xFFFFFFFFu, "mini(1, 0xFFFFFFFF)");
            t.Equals(laneBits(low, 1), 0x00000000u, "mini(0x7FC00000, 0)");
            t.Equals(laneBits(low, 2), 0x80000000u, "mini(+0, -0) is -0");
            t.Equals(laneBits(low, 3), bitsOf(-2.0f), "mini(-1, -2)");
        });

        // MKSM: every context has VF0 hardwired, also the ones built for started threads, handlers and callbacks.
        tc.Run("a new context has VF0 hardwired to (0, 0, 0, 1)", [](TestCase &t)
        {
            const R5900Context ctx{};
            t.Equals(laneBits(ctx.vu0_vf[0], 0), 0x00000000u, "VF0.x");
            t.Equals(laneBits(ctx.vu0_vf[0], 1), 0x00000000u, "VF0.y");
            t.Equals(laneBits(ctx.vu0_vf[0], 2), 0x00000000u, "VF0.z");
            t.Equals(laneBits(ctx.vu0_vf[0], 3), bitsOf(1.0f), "VF0.w");
        });

        // MKSM: FTOI saturates and CLIP compares the bit patterns with |w|.
        tc.Run("VU FTOI saturates and CLIP compares with the magnitude of w", [](TestCase &t)
        {
            alignas(16) int32_t out[4];
            // MKSM: volatile inputs. With constant inputs GCC folds _mm_cvttps_epi32 at compile time and saturates to
            // 0x7FFFFFFF where the CPU gives 0x80000000, so the XOR in ps2_vu_ftoi gave a wrong value on Linux only.
            volatile float ftoiIn[4] = {5.75f, 3.0e9f, -3.0e9f, floatOf(0x7FFFFFFFu)};
            _mm_store_si128(reinterpret_cast<__m128i *>(out),
                            ps2_vu_ftoi(_mm_set_ps(ftoiIn[3], ftoiIn[2], ftoiIn[1], ftoiIn[0])));
            t.Equals(out[0], 5, "5.75 truncates to 5");
            t.Equals(static_cast<uint32_t>(out[1]), 0x7FFFFFFFu, "3e9 saturates to the largest integer");
            t.Equals(static_cast<uint32_t>(out[2]), 0x80000000u, "-3e9 saturates to the smallest integer");
            t.Equals(static_cast<uint32_t>(out[3]), 0x7FFFFFFFu, "an exponent-255 pattern is a large positive number");

            uint32_t above = 0u, below = 0u;
            ps2_vu_clip_masks(_mm_set_ps(0.0f, 0.5f, -3.0f, 2.0f), _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f), above, below);
            t.Equals(above & 7u, 1u, "x = 2 is above +1");
            t.Equals(below & 7u, 2u, "y = -3 is below -1");
            ps2_vu_clip_masks(_mm_set_ps(0.0f, 0.0f, 0.0f, 0.5f), _mm_set_ps(-1.0f, 0.0f, 0.0f, 0.0f), above, below);
            t.Equals(above & 7u, 0u, "w = -1 limits like +1: 0.5 is not above it");
            t.Equals(below & 7u, 0u, "and not below it");
            ps2_vu_clip_masks(_mm_set_ps(0.0f, floatOf(0x7FFFFFFFu), floatOf(0x7FFFFFFFu), floatOf(0x7FFFFFFFu)),
                              _mm_setzero_ps(), above, below);
            t.Equals(above & 7u, 7u, "exponent-255 patterns are above a zero w");
            t.Equals(below & 7u, 0u, "and not below it");
        });

        // MKSM: the compares in the PS2's number format (hardware rows of ps2autotests, tests/cpu/ee_fpu/compare):
        // exponent 255 is an ordinary exponent, exponent 0 is zero. Host compares are false for the patterns the host
        // reads as NaN, such as the 0x7FFFFFFF that 1/0 gives.
        tc.Run("FPU compares order sign and magnitude, with no NaN and exponent 0 as zero", [](TestCase &t)
        {
            const float one = 1.0f;
            const float huge = floatOf(0x7FFFFFFFu);
            t.IsTrue(FPU_C_OLT_S(one, floatOf(0x7F7FFFFFu)), "lt 1, max");
            t.IsTrue(FPU_C_OLT_S(one, huge), "lt 1, 7fffffff");
            t.IsTrue(FPU_C_EQ_S(huge, huge), "eq 7fffffff, 7fffffff");
            t.IsTrue(FPU_C_OLE_S(0.0f, huge), "le 0, 7fffffff");
            t.IsTrue(FPU_C_EQ_S(0.0f, floatOf(0x00000001u)), "eq 0, 00000001");
            t.IsFalse(FPU_C_OLT_S(0.0f, floatOf(0x00000001u)), "lt 0, 00000001");
            t.IsTrue(FPU_C_OLT_S(floatOf(0x7F800000u), floatOf(0x7F800001u)), "lt 7f800000, 7f800001");
            t.IsTrue(FPU_C_EQ_S(0.0f, floatOf(0x80000000u)), "eq +0, -0");
            t.IsTrue(FPU_C_OLT_S(floatOf(0xFFFFFFFFu), -1.0f), "lt ffffffff, -1");
            t.IsTrue(FPU_C_OLT_S(-2.0f, -1.0f), "lt -2, -1");
            t.IsFalse(FPU_C_OLT_S(2.0f, 1.0f), "lt 2, 1");
            t.IsTrue(FPU_C_OLE_S(1.0f, 1.0f), "le 1, 1");
            t.IsFalse(FPU_C_EQ_S(1.0f, 2.0f), "eq 1, 2");
            // the quotient of a division by zero compares as the largest number
            const float quotient = FPU_DIV_S(one, 0.0f);
            t.IsTrue(FPU_C_OLT_S(100.0f, quotient), "lt 100, 1/0");
            t.IsTrue(FPU_C_EQ_S(quotient, quotient), "eq 1/0, 1/0");
        });

        // MKSM: ABS.S clears the sign bit and leaves the rest of the pattern (hardware row "abs CF_MAX_EXP: 7f800001").
        tc.Run("ABS.S only clears the sign bit", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_ABS_S(floatOf(0xFF800001u))), 0x7F800001u, "abs ff800001");
            t.Equals(bitsOf(FPU_ABS_S(floatOf(0x7F800001u))), 0x7F800001u, "abs 7f800001");
            t.Equals(bitsOf(FPU_ABS_S(floatOf(0xFFBFFFFFu))), 0x7FBFFFFFu, "abs ffbfffff");
            t.Equals(bitsOf(FPU_ABS_S(-2.5f)), bitsOf(2.5f), "abs -2.5");
            t.Equals(bitsOf(FPU_ABS_S(floatOf(0x80000000u))), 0x00000000u, "abs -0");
        });

        // MKSM: SQRT.S fd, ft: the operand is in the ft field and the fs field is zero (0x460C0044 is
        // "sqrt.s $f1, $f12" in the game). The translator took fs: every square root was the root of $f0.
        tc.Run("SQRT.S takes its operand from ft", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            const std::string root = gen.translateInstruction(makeCop1S(COP1_S_SQRT, 1, 0, 12));
            t.IsTrue(root.find("ctx->f[1] = FPU_SQRT_S(ctx->f[12])") != std::string::npos,
                     "SQRT.S should write sqrt(ft) to fd but got: " + root);
        });

        tc.Run("DIV.S and RSQRT.S translate to the PS2 semantics helpers", [](TestCase &t)
        {
            CodeGenerator gen({}, {});

            // fd = f2, fs = f3, ft = f4 (all distinct so a wrong operand shows up)
            const std::string div = gen.translateInstruction(makeCop1S(COP1_S_DIV, 2, 3, 4));
            t.IsTrue(div.find("ctx->f[2] = FPU_DIV_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "DIV.S should write fs / ft to fd but got: " + div);
            t.IsTrue(div.find("INFINITY") == std::string::npos, "DIV.S must not produce IEEE infinity but got: " + div);

            const std::string rsqrt = gen.translateInstruction(makeCop1S(COP1_S_RSQRT, 2, 3, 4));
            t.IsTrue(rsqrt.find("ctx->f[2] = FPU_RSQRT_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "RSQRT.S should compute fs / sqrt(ft) but got: " + rsqrt);
        });

        tc.Run("FPU CVT.S.W rounds toward zero like the hardware", [](TestCase &t)
        {
            // Inputs and results from ps2autotests tests/cpu/ee_fpu/convert.expected (cvt.s.w).
            const struct
            {
                uint32_t input;
                uint32_t result;
            } cases[] = {
                {0x00000000u, 0x00000000u}, {0x80000000u, 0xCF000000u}, {0x3F800000u, 0x4E7E0000u},
                {0x40000000u, 0x4E800000u}, {0x40400000u, 0x4E808000u}, {0x7FFFFFFFu, 0x4EFFFFFFu},
                {0xFFFFFFFFu, 0xBF800000u}, {0x7F800000u, 0x4EFF0000u}, {0xFF800000u, 0xCB000000u},
                {0x00000005u, 0x40A00000u}, {0x0000FFFFu, 0x477FFF00u}, {0x4F000000u, 0x4E9E0000u},
                {0xCF000000u, 0xCE440000u}, {0x4EFFFFFFu, 0x4E9DFFFFu}, {0xCEFFFFFFu, 0xCE440000u},
                {0x3FBEB852u, 0x4E7EFAE1u}, {0x3FC00000u, 0x4E7F0000u}, {0x3FC147AEu, 0x4E7F051Eu},
                {0xBFBEB852u, 0xCE80828Fu}, {0xBFC00000u, 0xCE808000u}, {0xBFC147AEu, 0xCE807D70u},
                {0x3FFFFFFFu, 0x4E7FFFFFu}, {0x7F800001u, 0x4EFF0000u}, {0x00000001u, 0x3F800000u},
                {0x00001337u, 0x4599B800u}, {0xDEADBEEFu, 0xCE054904u},
            };
            for (const auto &c : cases)
            {
                char message[96];
                std::snprintf(message, sizeof(message), "cvt.s.w %08x", c.input);
                t.Equals(bitsOf(FPU_CVT_S_W(static_cast<int32_t>(c.input))), c.result, message);
            }
        });
    });
}
