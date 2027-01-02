#pragma once

// Builds without AVX-512 compile the AVX-512 bpp9000 engine through SIMDe, which maps each AVX-512 intrinsic to the
// native instruction set. __AVX512F__ stays undefined, so everything else in the translation unit keeps its own path.
#ifndef __AVX512F__

#include <lib/platform_common/qintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <cpuid.h>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
// MSVC declares the AVX-512 types without /arch:AVX512 too, so SIMDe's own typedefs of them would collide.
#define __m512 simde__m512
#define __m512i simde__m512i
#define __m512d simde__m512d
#define __m128bh simde__m128bh
#define __m256bh simde__m256bh
#define __m512bh simde__m512bh
#define __m128h simde__m128h
#define __m256h simde__m256h
#define __m512h simde__m512h
#define LITE_SIMD_INLINE static __forceinline
#else
// 512-bit values travel through memory when a call is not inlined.
#define LITE_SIMD_INLINE static inline __attribute__((always_inline))
#endif

#define SIMDE_ENABLE_NATIVE_ALIASES
#if defined(_MSC_VER) && !defined(__clang__)
// The test build treats warnings as errors, and SIMDe's portable fallbacks narrow integers.
#pragma warning(push, 0)
#endif
#include <lib/platform_common/simde/x86/avx512.h>
#include <lib/platform_common/simde/x86/bmi.h>
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

// A 512-bit value as its two 256-bit halves.
struct LiteYmmPair
{
    __m256i lo;
    __m256i hi;
};

LITE_SIMD_INLINE LiteYmmPair liteSplit512(__m512i value)
{
    LiteYmmPair halves;
    simde_memcpy(&halves, &value, sizeof(halves));
    return halves;
}

LITE_SIMD_INLINE __m512i liteJoin512(__m256i lo, __m256i hi)
{
    const LiteYmmPair halves = { lo, hi };
    __m512i value;
    simde_memcpy(&value, &halves, sizeof(value));
    return value;
}

// Bit i of mask -> byte i all-ones.
LITE_SIMD_INLINE __m256i liteMaskToBytes(unsigned int mask)
{
    const __m256i byteOfLane = _mm256_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3);
    const __m256i bitOfByte = _mm256_set1_epi64x((long long)0x8040201008040201ULL);
    const __m256i spread = _mm256_shuffle_epi8(_mm256_set1_epi32((int)mask), byteOfLane);
    return _mm256_cmpeq_epi8(_mm256_and_si256(spread, bitOfByte), bitOfByte);
}

// Bit i of mask -> qword i all-ones (4 lanes).
LITE_SIMD_INLINE __m256i liteMaskToQwords(unsigned int mask)
{
    const __m256i bitOfLane = _mm256_setr_epi64x(1, 2, 4, 8);
    return _mm256_cmpeq_epi64(_mm256_and_si256(_mm256_set1_epi64x((long long)mask), bitOfLane), bitOfLane);
}

LITE_SIMD_INLINE unsigned int liteDwordsToMask(__m256i lanes)
{
    return (unsigned int)_mm256_movemask_ps(_mm256_castsi256_ps(lanes));
}

LITE_SIMD_INLINE unsigned int liteQwordsToMask(__m256i lanes)
{
    return (unsigned int)_mm256_movemask_pd(_mm256_castsi256_pd(lanes));
}

LITE_SIMD_INLINE __m512i liteSet1Epi8(char value)
{
    const __m256i half = _mm256_set1_epi8(value);
    return liteJoin512(half, half);
}
#undef _mm512_set1_epi8
#define _mm512_set1_epi8(value) liteSet1Epi8((char)(value))

// --- ternary logic ---

// a ? b : c bit by bit.
LITE_SIMD_INLINE __m128i liteSelectBits128(__m128i a, __m128i b, __m128i c)
{
    return _mm_or_si128(_mm_and_si128(a, b), _mm_andnot_si128(a, c));
}

LITE_SIMD_INLINE __m256i liteSelectBits256(__m256i a, __m256i b, __m256i c)
{
    return _mm256_or_si256(_mm256_and_si256(a, b), _mm256_andnot_si256(a, c));
}

LITE_SIMD_INLINE __m512i liteSelectBits512(__m512i a, __m512i b, __m512i c)
{
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    const LiteYmmPair z = liteSplit512(c);
    return liteJoin512(liteSelectBits256(x.lo, y.lo, z.lo), liteSelectBits256(x.hi, y.hi, z.hi));
}

// SIMDe's version switches over all 256 truth tables and MSVC runs out of memory on it. The table is pasted into the
// name, so a table the engine starts to use fails to compile until it is added: 0xCA is a ? b : c, 0xF8 is a | (b & c).
#define liteTernary128_0xCA(a, b, c) liteSelectBits128((a), (b), (c))
#define liteTernary512_0xCA(a, b, c) liteSelectBits512((a), (b), (c))
#define liteTernary512_0xF8(a, b, c) _mm512_or_si512((a), _mm512_and_si512((b), (c)))
#undef _mm_ternarylogic_epi64
#define _mm_ternarylogic_epi64(a, b, c, table) liteTernary128_##table((a), (b), (c))
#undef _mm512_ternarylogic_epi64
#define _mm512_ternarylogic_epi64(a, b, c, table) liteTernary512_##table((a), (b), (c))

// --- byte masks ---

LITE_SIMD_INLINE __m256i liteMaskMovEpi8_256(__m256i src, unsigned int mask, __m256i a)
{
    return _mm256_blendv_epi8(src, a, liteMaskToBytes(mask));
}

LITE_SIMD_INLINE __m512i liteMaskMovEpi8_512(__m512i src, unsigned long long mask, __m512i a)
{
    const LiteYmmPair s = liteSplit512(src);
    const LiteYmmPair v = liteSplit512(a);
    return liteJoin512(liteMaskMovEpi8_256(s.lo, (unsigned int)mask, v.lo), liteMaskMovEpi8_256(s.hi, (unsigned int)(mask >> 32), v.hi));
}

// Bit i set where byte i of a & b is not zero.
LITE_SIMD_INLINE unsigned int liteTestEpi8Mask256(__m256i a, __m256i b)
{
    return ~(unsigned int)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_and_si256(a, b), _mm256_setzero_si256()));
}

LITE_SIMD_INLINE unsigned long long liteTestEpi8Mask512(__m512i a, __m512i b)
{
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    return (unsigned long long)liteTestEpi8Mask256(x.lo, y.lo) | ((unsigned long long)liteTestEpi8Mask256(x.hi, y.hi) << 32);
}

#undef _mm512_mask_mov_epi8
#define _mm512_mask_mov_epi8(src, mask, a) liteMaskMovEpi8_512((src), (unsigned long long)(mask), (a))
#undef _mm512_test_epi8_mask
#define _mm512_test_epi8_mask(a, b) ((__mmask64)liteTestEpi8Mask512((a), (b)))
#undef _mm512_mask2_permutex2var_epi8
#define _mm512_mask2_permutex2var_epi8(a, idx, mask, b) liteMaskMovEpi8_512((idx), (unsigned long long)(mask), _mm512_permutex2var_epi8((a), (idx), (b)))
// Reads all 32 bytes, unlike the instruction: the engine only names whole 32-lane rows of its lane state.
#undef _mm256_mask_loadu_epi8
#define _mm256_mask_loadu_epi8(src, mask, address) liteMaskMovEpi8_256((src), (unsigned int)(mask), _mm256_loadu_si256((const __m256i*)(address)))

// --- dword and qword masks (16 and 8 lanes) ---

LITE_SIMD_INLINE unsigned int liteCmpeqEpi32Mask(__m512i a, __m512i b)
{
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    return liteDwordsToMask(_mm256_cmpeq_epi32(x.lo, y.lo)) | (liteDwordsToMask(_mm256_cmpeq_epi32(x.hi, y.hi)) << 8);
}

LITE_SIMD_INLINE __m512i liteMaskMovEpi64(__m512i src, unsigned int mask, __m512i a)
{
    const LiteYmmPair s = liteSplit512(src);
    const LiteYmmPair v = liteSplit512(a);
    return liteJoin512(_mm256_blendv_epi8(s.lo, v.lo, liteMaskToQwords(mask & 0x0F)), _mm256_blendv_epi8(s.hi, v.hi, liteMaskToQwords((mask >> 4) & 0x0F)));
}

LITE_SIMD_INLINE unsigned int liteCmpeqEpi64Mask(__m512i a, __m512i b)
{
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    return liteQwordsToMask(_mm256_cmpeq_epi64(x.lo, y.lo)) | (liteQwordsToMask(_mm256_cmpeq_epi64(x.hi, y.hi)) << 4);
}

// Unsigned a > b per qword: flipping the sign bit turns it into the signed compare.
LITE_SIMD_INLINE unsigned int liteCmpgtEpu64Mask(__m512i a, __m512i b)
{
    const __m256i signBit = _mm256_set1_epi64x((long long)0x8000000000000000ULL);
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    return liteQwordsToMask(_mm256_cmpgt_epi64(_mm256_xor_si256(x.lo, signBit), _mm256_xor_si256(y.lo, signBit)))
        | (liteQwordsToMask(_mm256_cmpgt_epi64(_mm256_xor_si256(x.hi, signBit), _mm256_xor_si256(y.hi, signBit))) << 4);
}

#undef _mm512_cmpneq_epi32_mask
#define _mm512_cmpneq_epi32_mask(a, b) ((__mmask16)(~liteCmpeqEpi32Mask((a), (b)) & 0xFFFF))
#undef _mm512_mask_mov_epi64
#define _mm512_mask_mov_epi64(src, mask, a) liteMaskMovEpi64((src), (unsigned int)(mask), (a))
#undef _mm512_mask_blend_epi64
#define _mm512_mask_blend_epi64(mask, a, b) liteMaskMovEpi64((a), (unsigned int)(mask), (b))
#undef _mm512_mask_sub_epi64
#define _mm512_mask_sub_epi64(src, mask, a, b) liteMaskMovEpi64((src), (unsigned int)(mask), _mm512_sub_epi64((a), (b)))
#undef _mm512_cmpeq_epu64_mask
#define _mm512_cmpeq_epu64_mask(a, b) ((__mmask8)liteCmpeqEpi64Mask((a), (b)))
#undef _mm512_cmpneq_epu64_mask
#define _mm512_cmpneq_epu64_mask(a, b) ((__mmask8)(~liteCmpeqEpi64Mask((a), (b)) & 0xFF))
#undef _mm512_cmplt_epu64_mask
#define _mm512_cmplt_epu64_mask(a, b) ((__mmask8)liteCmpgtEpu64Mask((b), (a)))
#undef _mm512_cmple_epu64_mask
#define _mm512_cmple_epu64_mask(a, b) ((__mmask8)(~liteCmpgtEpu64Mask((a), (b)) & 0xFF))
#undef _mm512_test_epi64_mask
#define _mm512_test_epi64_mask(a, b) ((__mmask8)(~liteCmpeqEpi64Mask(_mm512_and_si512((a), (b)), _mm512_setzero_si512()) & 0xFF))

// --- trit codes ---

#ifndef __GFNI__
// The engine multiplies its trit codes 0x01, 0xBC and 0xBD only, and the low nibble of a + b names their GF(2^8) product.
LITE_SIMD_INLINE __m256i liteTritCodeProduct(__m256i a, __m256i b)
{
    const __m256i productOfNibble = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 0, 0x01, 0, 0, 0, 0, 0, (char)0xBD, 0x01, (char)0xBC, 0, 0, (char)0xBC, (char)0xBD, 0));
    return _mm256_shuffle_epi8(productOfNibble, _mm256_and_si256(_mm256_add_epi8(a, b), _mm256_set1_epi8(0x0F)));
}
#undef _mm256_gf2p8mul_epi8
#define _mm256_gf2p8mul_epi8(a, b) liteTritCodeProduct((a), (b))
#endif

// --- bit deposit and extract ---

#ifndef SIMDE_X86_BMI2_NATIVE
// The AVX2 build also runs on CPUs without BMI2, and on CPUs that have it but run pdep and pext in microcode, slower
// than the software versions below. So the instructions are used only on CPUs known to run them fast.

// maxLeaf to vendorEdx are CPUID leaf 0, signature is leaf 1 EAX and features is leaf 7 EBX.
static inline bool liteIsFastBmi2Cpu(unsigned int maxLeaf, unsigned int vendorEbx, unsigned int vendorEcx, unsigned int vendorEdx,
    unsigned int signature, unsigned int features)
{
    if (maxLeaf < 7 || (features & (1u << 8)) == 0)
    {
        return false;
    }
    // "GenuineIntel": every Intel CPU with BMI2.
    if (vendorEbx == 0x756E6547u && vendorEdx == 0x49656E69u && vendorEcx == 0x6C65746Eu)
    {
        return true;
    }
    // "AuthenticAMD": Zen 3 (family 19h) and later.
    if (vendorEbx == 0x68747541u && vendorEdx == 0x69746E65u && vendorEcx == 0x444D4163u)
    {
        unsigned int family = (signature >> 8) & 0x0F;
        if (family == 0x0F)
        {
            family += (signature >> 20) & 0xFF;
        }
        return family >= 0x19;
    }
    return false;
}

static inline bool liteDetectFastBmi2()
{
#if defined(_MSC_VER) && defined(_M_X64)
    int leaf0[4], leaf1[4], leaf7[4] = { 0, 0, 0, 0 };
    __cpuid(leaf0, 0);
    __cpuid(leaf1, 1);
    if (leaf0[0] >= 7)
    {
        __cpuidex(leaf7, 7, 0);
    }
    return liteIsFastBmi2Cpu((unsigned int)leaf0[0], (unsigned int)leaf0[1], (unsigned int)leaf0[2], (unsigned int)leaf0[3],
        (unsigned int)leaf1[0], (unsigned int)leaf7[1]);
#elif defined(__x86_64__)
    unsigned int maxLeaf = 0, vendorEbx = 0, vendorEcx = 0, vendorEdx = 0;
    unsigned int signature = 0, features = 0, unusedA = 0, unusedB = 0, unusedC = 0, unusedD = 0;
    __get_cpuid(0, &maxLeaf, &vendorEbx, &vendorEcx, &vendorEdx);
    __get_cpuid(1, &signature, &unusedB, &unusedC, &unusedD);
    __get_cpuid_count(7, 0, &unusedA, &features, &unusedC, &unusedD);
    return liteIsFastBmi2Cpu(maxLeaf, vendorEbx, vendorEcx, vendorEdx, signature, features);
#else
    return false;
#endif
}

// False until it is initialized, which only selects the software versions.
inline bool liteFastBmi2 = liteDetectFastBmi2();

#if (defined(_MSC_VER) && defined(_M_X64)) || defined(__x86_64__)
#define LITE_HAS_NATIVE_BMI2
// SIMDe's aliases hide the intrinsics, and GCC and Clang only inline them into code that is built for BMI2.
LITE_SIMD_INLINE unsigned long long liteNativePdepU64(unsigned long long value, unsigned long long mask)
{
#if defined(_MSC_VER) && !defined(__clang__)
#undef _pdep_u64
    return _pdep_u64(value, mask);
#else
    unsigned long long result;
    __asm__("pdepq %2, %1, %0" : "=r"(result) : "r"(value), "r"(mask));
    return result;
#endif
}

LITE_SIMD_INLINE unsigned long long liteNativePextU64(unsigned long long value, unsigned long long mask)
{
#if defined(_MSC_VER) && !defined(__clang__)
#undef _pext_u64
    return _pext_u64(value, mask);
#else
    unsigned long long result;
    __asm__("pextq %2, %1, %0" : "=r"(result) : "r"(value), "r"(mask));
    return result;
#endif
}

// The engine's lrsInterleave3 with the instruction. The choice is made once per call, because a test in the loop keeps
// the compiler from vectorizing the software version.
static inline void liteNativeInterleave3(const unsigned long long* v0, const unsigned long long* v1, const unsigned long long* v2,
    unsigned long long* out, unsigned long long words)
{
    constexpr unsigned long long m0 = 0x9249249249249249ULL;
    constexpr unsigned long long m1 = 0x2492492492492492ULL;
    constexpr unsigned long long m2 = 0x4924924924924924ULL;
    for (unsigned long long j = 0; j < words; ++j)
    {
        const unsigned long long a = v0[j];
        const unsigned long long b = v1[j];
        const unsigned long long c = v2[j];
        out[3 * j + 0] = liteNativePdepU64(a, m0) | liteNativePdepU64(b, m1) | liteNativePdepU64(c, m2);
        out[3 * j + 1] = liteNativePdepU64(a >> 22, m2) | liteNativePdepU64(b >> 21, m0) | liteNativePdepU64(c >> 21, m1);
        out[3 * j + 2] = liteNativePdepU64(a >> 43, m1) | liteNativePdepU64(b >> 43, m2) | liteNativePdepU64(c >> 42, m0);
    }
}
#endif

// Bit k of value to bit 3 * k, for k below 21.
LITE_SIMD_INLINE unsigned long long liteSpreadByThree(unsigned long long value)
{
    value &= 0x1FFFFFULL;
    value = (value | (value << 32)) & 0x001F00000000FFFFULL;
    value = (value | (value << 16)) & 0x001F0000FF0000FFULL;
    value = (value | (value << 8)) & 0x100F00F00F00F00FULL;
    value = (value | (value << 4)) & 0x10C30C30C30C30C3ULL;
    value = (value | (value << 2)) & 0x1249249249249249ULL;
    return value;
}

// The engine deposits into every third bit, which SIMDe's bit loop makes its slowest step.
LITE_SIMD_INLINE unsigned long long litePdepU64(unsigned long long value, unsigned long long mask)
{
    if (mask == 0x9249249249249249ULL)
    {
        return liteSpreadByThree(value) | ((value >> 21) << 63);
    }
    if (mask == 0x2492492492492492ULL)
    {
        return liteSpreadByThree(value) << 1;
    }
    if (mask == 0x4924924924924924ULL)
    {
        return liteSpreadByThree(value) << 2;
    }
    return simde_pdep_u64(value, mask);
}
#undef _pdep_u64
#define _pdep_u64(value, mask) litePdepU64((value), (mask))

// The bits of value that mask selects, packed to the low end: each pass moves the bits that have an odd number of
// unselected bits below them, counted in blocks of 1 << pass.
LITE_SIMD_INLINE unsigned long long litePextU64(unsigned long long value, unsigned long long mask)
{
#ifdef LITE_HAS_NATIVE_BMI2
    if (liteFastBmi2)
    {
        return liteNativePextU64(value, mask);
    }
#endif
    value &= mask;
    unsigned long long unselectedBelow = ~mask << 1;
    for (unsigned int pass = 0; pass < 6; ++pass)
    {
        unsigned long long parity = unselectedBelow ^ (unselectedBelow << 1);
        parity ^= parity << 2;
        parity ^= parity << 4;
        parity ^= parity << 8;
        parity ^= parity << 16;
        parity ^= parity << 32;
        const unsigned long long moving = parity & mask;
        mask = (mask ^ moving) | (moving >> (1u << pass));
        const unsigned long long moved = value & moving;
        value = (value ^ moved) | (moved >> (1u << pass));
        unselectedBelow &= ~parity;
    }
    return value;
}
#undef _pext_u64
#define _pext_u64(value, mask) litePextU64((value), (mask))
#endif

#endif
