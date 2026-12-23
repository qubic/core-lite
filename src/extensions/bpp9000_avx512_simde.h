#pragma once

// Builds without AVX-512 compile the AVX-512 bpp9000 engine through SIMDe, which maps each AVX-512 intrinsic to the
// native instruction set. __AVX512F__ stays undefined, so everything else in the translation unit keeps its own path.
#ifndef __AVX512F__

#include <lib/platform_common/qintrin.h>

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

// Upstream SIMDe defines these as `(k1) & call(...)` with no outer parentheses, so `(cast)MACRO << n` misparses.
// The vendored copy adds them; without them sizeof binds to (k1) alone and this stops being a constant expression.
#define LITE_SIMDE_MASK_CMP_IS_PARENTHESIZED(macro, maskType, zero) \
    static_assert(sizeof macro((maskType)0, zero, zero, 0) == sizeof(int), #macro " lost its outer parentheses")
LITE_SIMDE_MASK_CMP_IS_PARENTHESIZED(simde_mm512_mask_cmp_epi16_mask, simde__mmask32, simde_mm512_setzero_si512());
LITE_SIMDE_MASK_CMP_IS_PARENTHESIZED(simde_mm512_mask_cmp_epu16_mask, simde__mmask32, simde_mm512_setzero_si512());
LITE_SIMDE_MASK_CMP_IS_PARENTHESIZED(simde_mm256_mask_cmp_epu32_mask, simde__mmask8, simde_mm256_setzero_si256());
LITE_SIMDE_MASK_CMP_IS_PARENTHESIZED(simde_mm512_mask_cmp_epu32_mask, simde__mmask16, simde_mm512_setzero_si512());
LITE_SIMDE_MASK_CMP_IS_PARENTHESIZED(simde_mm512_mask_cmp_epu64_mask, simde__mmask8, simde_mm512_setzero_si512());
#undef LITE_SIMDE_MASK_CMP_IS_PARENTHESIZED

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

// Bit i of mask -> dword i all-ones (8 lanes).
LITE_SIMD_INLINE __m256i liteMaskToDwords(unsigned int mask)
{
    const __m256i bitOfLane = _mm256_setr_epi32(1, 2, 4, 8, 16, 32, 64, 128);
    return _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_set1_epi32((int)mask), bitOfLane), bitOfLane);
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

LITE_SIMD_INLINE unsigned long long liteBytesToMask512(__m256i lo, __m256i hi)
{
    return (unsigned long long)(unsigned int)_mm256_movemask_epi8(lo) | ((unsigned long long)(unsigned int)_mm256_movemask_epi8(hi) << 32);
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
// name, so a table the engine starts to use fails to compile until it is added: 0xCA is a ? b : c, 0xD8 is c ? b : a.
#define liteTernary128_0xCA(a, b, c) liteSelectBits128((a), (b), (c))
#define liteTernary256_0xD8(a, b, c) liteSelectBits256((c), (b), (a))
#define liteTernary512_0xCA(a, b, c) liteSelectBits512((a), (b), (c))
#undef _mm_ternarylogic_epi64
#define _mm_ternarylogic_epi64(a, b, c, table) liteTernary128_##table((a), (b), (c))
#undef _mm256_ternarylogic_epi32
#define _mm256_ternarylogic_epi32(a, b, c, table) liteTernary256_##table((a), (b), (c))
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

LITE_SIMD_INLINE unsigned long long liteCmpeqEpi8Mask512(__m512i a, __m512i b)
{
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    return liteBytesToMask512(_mm256_cmpeq_epi8(x.lo, y.lo), _mm256_cmpeq_epi8(x.hi, y.hi));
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
#undef _mm512_cmpneq_epi8_mask
#define _mm512_cmpneq_epi8_mask(a, b) ((__mmask64)~liteCmpeqEpi8Mask512((a), (b)))
#undef _mm256_test_epi8_mask
#define _mm256_test_epi8_mask(a, b) ((__mmask32)liteTestEpi8Mask256((a), (b)))
#undef _mm512_test_epi8_mask
#define _mm512_test_epi8_mask(a, b) ((__mmask64)liteTestEpi8Mask512((a), (b)))
#undef _mm512_mask2_permutex2var_epi8
#define _mm512_mask2_permutex2var_epi8(a, idx, mask, b) liteMaskMovEpi8_512((idx), (unsigned long long)(mask), _mm512_permutex2var_epi8((a), (idx), (b)))
// Reads all 32 bytes, unlike the instruction: the engine only names whole 32-lane rows of its lane state.
#undef _mm256_mask_loadu_epi8
#define _mm256_mask_loadu_epi8(src, mask, address) liteMaskMovEpi8_256((src), (unsigned int)(mask), _mm256_loadu_si256((const __m256i*)(address)))

// --- dword and qword masks (16 and 8 lanes) ---

LITE_SIMD_INLINE __m512i liteMaskMovEpi32(__m512i src, unsigned int mask, __m512i a)
{
    const LiteYmmPair s = liteSplit512(src);
    const LiteYmmPair v = liteSplit512(a);
    return liteJoin512(_mm256_blendv_epi8(s.lo, v.lo, liteMaskToDwords(mask & 0xFF)), _mm256_blendv_epi8(s.hi, v.hi, liteMaskToDwords((mask >> 8) & 0xFF)));
}

LITE_SIMD_INLINE __m512i liteMaskMovEpi64(__m512i src, unsigned int mask, __m512i a)
{
    const LiteYmmPair s = liteSplit512(src);
    const LiteYmmPair v = liteSplit512(a);
    return liteJoin512(_mm256_blendv_epi8(s.lo, v.lo, liteMaskToQwords(mask & 0x0F)), _mm256_blendv_epi8(s.hi, v.hi, liteMaskToQwords((mask >> 4) & 0x0F)));
}

LITE_SIMD_INLINE unsigned int liteCmpeqEpi32Mask(__m512i a, __m512i b)
{
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    return liteDwordsToMask(_mm256_cmpeq_epi32(x.lo, y.lo)) | (liteDwordsToMask(_mm256_cmpeq_epi32(x.hi, y.hi)) << 8);
}

// Signed a > b per dword.
LITE_SIMD_INLINE unsigned int liteCmpgtEpi32Mask(__m512i a, __m512i b)
{
    const LiteYmmPair x = liteSplit512(a);
    const LiteYmmPair y = liteSplit512(b);
    return liteDwordsToMask(_mm256_cmpgt_epi32(x.lo, y.lo)) | (liteDwordsToMask(_mm256_cmpgt_epi32(x.hi, y.hi)) << 8);
}

// Unsigned a > b per dword: flipping the sign bit turns it into the signed compare.
LITE_SIMD_INLINE unsigned int liteCmpgtEpu32Mask(__m512i a, __m512i b)
{
    const __m512i signBit = _mm512_set1_epi32((int)0x80000000U);
    return liteCmpgtEpi32Mask(_mm512_xor_si512(a, signBit), _mm512_xor_si512(b, signBit));
}

#undef _mm512_mask_mov_epi32
#define _mm512_mask_mov_epi32(src, mask, a) liteMaskMovEpi32((src), (unsigned int)(mask), (a))
#undef _mm512_maskz_mov_epi32
#define _mm512_maskz_mov_epi32(mask, a) liteMaskMovEpi32(_mm512_setzero_si512(), (unsigned int)(mask), (a))
#undef _mm512_mask_add_epi32
#define _mm512_mask_add_epi32(src, mask, a, b) liteMaskMovEpi32((src), (unsigned int)(mask), _mm512_add_epi32((a), (b)))
#undef _mm512_cmpneq_epi32_mask
#define _mm512_cmpneq_epi32_mask(a, b) ((__mmask16)(~liteCmpeqEpi32Mask((a), (b)) & 0xFFFF))
#undef _mm512_mask_cmpneq_epi32_mask
#define _mm512_mask_cmpneq_epi32_mask(mask, a, b) ((__mmask16)((unsigned int)(mask) & ~liteCmpeqEpi32Mask((a), (b)) & 0xFFFF))
#undef _mm512_mask_cmpeq_epi32_mask
#define _mm512_mask_cmpeq_epi32_mask(mask, a, b) ((__mmask16)((unsigned int)(mask) & liteCmpeqEpi32Mask((a), (b))))
#undef _mm512_mask_cmpge_epi32_mask
#define _mm512_mask_cmpge_epi32_mask(mask, a, b) ((__mmask16)((unsigned int)(mask) & ~liteCmpgtEpi32Mask((b), (a)) & 0xFFFF))
#undef _mm512_mask_cmpgt_epu32_mask
#define _mm512_mask_cmpgt_epu32_mask(mask, a, b) ((__mmask16)((unsigned int)(mask) & liteCmpgtEpu32Mask((a), (b))))
#undef _mm512_mask_testn_epi32_mask
#define _mm512_mask_testn_epi32_mask(mask, a, b) ((__mmask16)((unsigned int)(mask) & liteCmpeqEpi32Mask(_mm512_and_si512((a), (b)), _mm512_setzero_si512())))
#undef _mm512_mask_or_epi64
#define _mm512_mask_or_epi64(src, mask, a, b) liteMaskMovEpi64((src), (unsigned int)(mask), _mm512_or_si512((a), (b)))
#undef _mm512_mask_srli_epi64
#define _mm512_mask_srli_epi64(src, mask, a, count) liteMaskMovEpi64((src), (unsigned int)(mask), _mm512_srli_epi64((a), (count)))

#endif
