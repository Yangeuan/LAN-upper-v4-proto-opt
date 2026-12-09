#ifndef SCOPE_SIMD_H
#define SCOPE_SIMD_H

#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#if defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#define SCOPE_SIMD_X86_GCC 1
#else
#define SCOPE_SIMD_X86_GCC 0
#endif

namespace ScopeSimd {

inline bool hasAvx2()
{
#if SCOPE_SIMD_X86_GCC
    static const bool supported = ([]() {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
    })();
    return supported;
#else
    return false;
#endif
}

// ---------------------------------------------------------------------------
// 1. int16 min/max
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2")))
inline void minMaxI16_avx2(const qint16 *src, int n, qint16 &outMin, qint16 &outMax)
{
    int i = 0;
    __m256i vmin = _mm256_set1_epi16(src[0]);
    __m256i vmax = vmin;
    for (; i + 16 <= n; i += 16) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        vmin = _mm256_min_epi16(vmin, v);
        vmax = _mm256_max_epi16(vmax, v);
    }
    qint16 tmpMin[16];
    qint16 tmpMax[16];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(tmpMin), vmin);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(tmpMax), vmax);
    qint16 mn = tmpMin[0];
    qint16 mx = tmpMax[0];
    for (int k = 1; k < 16; ++k) {
        if (tmpMin[k] < mn) mn = tmpMin[k];
        if (tmpMax[k] > mx) mx = tmpMax[k];
    }
    for (; i < n; ++i) {
        const qint16 v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    outMin = mn;
    outMax = mx;
}
#endif

inline void minMaxI16(const qint16 *src, int n, qint16 &outMin, qint16 &outMax)
{
    if (!src || n <= 0) {
        outMin = 0;
        outMax = 0;
        return;
    }
#if SCOPE_SIMD_X86_GCC
    if (n >= 32 && hasAvx2()) {
        minMaxI16_avx2(src, n, outMin, outMax);
        return;
    }
#endif
    qint16 mn = src[0];
    qint16 mx = mn;
    for (int i = 1; i < n; ++i) {
        const qint16 v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    outMin = mn;
    outMax = mx;
}

// ---------------------------------------------------------------------------
// 2. int16 min/max + exact int64 sum
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2")))
inline void minMaxSumI16_avx2(const qint16 *src, int n,
                              qint16 &outMin, qint16 &outMax, qint64 &outSum)
{
    int i = 0;
    __m256i vmin = _mm256_set1_epi16(src[0]);
    __m256i vmax = vmin;
    const __m256i ones = _mm256_set1_epi16(1);
    qint64 totalSum = 0;

    // Accumulate 32-bit pair sums in chunks of <= 16384 samples (max |pair| = 65536 -> 16384/16 * 65536 = 6.7e7 << INT32_MAX)
    while (i + 16 <= n) {
        const int chunkEnd = std::min(n, i + 16384);
        __m256i vsum32 = _mm256_setzero_si256();
        for (; i + 16 <= chunkEnd; i += 16) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
            vmin = _mm256_min_epi16(vmin, v);
            vmax = _mm256_max_epi16(vmax, v);
            vsum32 = _mm256_add_epi32(vsum32, _mm256_madd_epi16(v, ones));
        }
        qint32 s32[8];
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(s32), vsum32);
        for (int k = 0; k < 8; ++k) totalSum += qint64(s32[k]);
    }

    qint16 tmpMin[16];
    qint16 tmpMax[16];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(tmpMin), vmin);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(tmpMax), vmax);
    qint16 mn = tmpMin[0];
    qint16 mx = tmpMax[0];
    for (int k = 1; k < 16; ++k) {
        if (tmpMin[k] < mn) mn = tmpMin[k];
        if (tmpMax[k] > mx) mx = tmpMax[k];
    }
    for (; i < n; ++i) {
        const qint16 v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        totalSum += qint64(v);
    }
    outMin = mn;
    outMax = mx;
    outSum = totalSum;
}
#endif

inline void minMaxSumI16(const qint16 *src, int n,
                         qint16 &outMin, qint16 &outMax, qint64 &outSum)
{
    if (!src || n <= 0) {
        outMin = 0;
        outMax = 0;
        outSum = 0;
        return;
    }
#if SCOPE_SIMD_X86_GCC
    if (n >= 32 && hasAvx2()) {
        minMaxSumI16_avx2(src, n, outMin, outMax, outSum);
        return;
    }
#endif
    qint16 mn = src[0];
    qint16 mx = mn;
    qint64 s = mn;
    for (int i = 1; i < n; ++i) {
        const qint16 v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        s += v;
    }
    outMin = mn;
    outMax = mx;
    outSum = s;
}

// ---------------------------------------------------------------------------
// 3. int16 min/max + exact int64 sum + exact uint64 sum-of-squares
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2")))
inline void minMaxSumSumSqI16_avx2(const qint16 *src, int n,
                                   qint16 &outMin, qint16 &outMax,
                                   qint64 &outSum, quint64 &outSumSq)
{
    int i = 0;
    __m256i vmin = _mm256_set1_epi16(src[0]);
    __m256i vmax = vmin;
    const __m256i ones = _mm256_set1_epi16(1);
    const __m256i maskLow32 = _mm256_set1_epi64x(0x00000000FFFFFFFFLL);
    __m256i vsumSq64 = _mm256_setzero_si256();
    qint64 totalSum = 0;

    while (i + 16 <= n) {
        const int chunkEnd = std::min(n, i + 16384);
        __m256i vsum32 = _mm256_setzero_si256();
        for (; i + 16 <= chunkEnd; i += 16) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
            vmin = _mm256_min_epi16(vmin, v);
            vmax = _mm256_max_epi16(vmax, v);
            vsum32 = _mm256_add_epi32(vsum32, _mm256_madd_epi16(v, ones));
            // _mm256_madd_epi16(v, v) computes a^2+b^2 mod 2^32; for int16, max is 2*(-32768)^2 = 0x80000000,
            // which is exact when zero-extended as uint32 -> uint64!
            const __m256i sq = _mm256_madd_epi16(v, v);
            const __m256i sqLo = _mm256_and_si256(sq, maskLow32);
            const __m256i sqHi = _mm256_srli_epi64(sq, 32);
            vsumSq64 = _mm256_add_epi64(vsumSq64, _mm256_add_epi64(sqLo, sqHi));
        }
        qint32 s32[8];
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(s32), vsum32);
        for (int k = 0; k < 8; ++k) totalSum += qint64(s32[k]);
    }

    qint16 tmpMin[16];
    qint16 tmpMax[16];
    quint64 sq64[4];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(tmpMin), vmin);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(tmpMax), vmax);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(sq64), vsumSq64);

    qint16 mn = tmpMin[0];
    qint16 mx = tmpMax[0];
    for (int k = 1; k < 16; ++k) {
        if (tmpMin[k] < mn) mn = tmpMin[k];
        if (tmpMax[k] > mx) mx = tmpMax[k];
    }
    quint64 totalSumSq = sq64[0] + sq64[1] + sq64[2] + sq64[3];
    for (; i < n; ++i) {
        const qint16 v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        totalSum += qint64(v);
        const qint64 vv = qint64(v);
        totalSumSq += quint64(vv * vv);
    }
    outMin = mn;
    outMax = mx;
    outSum = totalSum;
    outSumSq = totalSumSq;
}
#endif

inline void minMaxSumSumSqI16(const qint16 *src, int n,
                              qint16 &outMin, qint16 &outMax,
                              qint64 &outSum, quint64 &outSumSq)
{
    if (!src || n <= 0) {
        outMin = 0;
        outMax = 0;
        outSum = 0;
        outSumSq = 0;
        return;
    }
#if SCOPE_SIMD_X86_GCC
    if (n >= 32 && hasAvx2()) {
        minMaxSumSumSqI16_avx2(src, n, outMin, outMax, outSum, outSumSq);
        return;
    }
#endif
    qint16 mn = src[0];
    qint16 mx = mn;
    qint64 s = 0;
    quint64 s2 = 0;
    for (int i = 0; i < n; ++i) {
        const qint16 v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        s += v;
        const qint64 vv = qint64(v);
        s2 += quint64(vv * vv);
    }
    outMin = mn;
    outMax = mx;
    outSum = s;
    outSumSq = s2;
}

// ---------------------------------------------------------------------------
// 4. int16 block peak (64-pt L1 pyramid) with exact min/max indices + sum
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2")))
inline void blockPeak64_avx2(const qint16 *src, int blockStart, int blkLen,
                             qint16 &outMin, int &outMinPt,
                             qint16 &outMax, int &outMaxPt,
                             qint64 &outSum)
{
    // Fast path for full 64-sample block (99.99% of blocks)
    if (blkLen == 64) {
        const __m256i ones = _mm256_set1_epi16(1);
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + 0));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + 16));
        const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + 32));
        const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + 48));

        __m256i vmin = _mm256_min_epi16(_mm256_min_epi16(v0, v1), _mm256_min_epi16(v2, v3));
        __m256i vmax = _mm256_max_epi16(_mm256_max_epi16(v0, v1), _mm256_max_epi16(v2, v3));

        __m256i s01 = _mm256_add_epi32(_mm256_madd_epi16(v0, ones), _mm256_madd_epi16(v1, ones));
        __m256i s23 = _mm256_add_epi32(_mm256_madd_epi16(v2, ones), _mm256_madd_epi16(v3, ones));
        __m256i sAll = _mm256_add_epi32(s01, s23);
        qint32 s32[8];
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(s32), sAll);
        outSum += qint64(s32[0]) + s32[1] + s32[2] + s32[3] + s32[4] + s32[5] + s32[6] + s32[7];

        // Horizontal reduction of 16-lane min/max
        __m128i mnLo = _mm256_castsi256_si128(vmin);
        __m128i mnHi = _mm256_extracti128_si256(vmin, 1);
        mnLo = _mm_min_epi16(mnLo, mnHi);
        mnLo = _mm_min_epi16(mnLo, _mm_srli_si128(mnLo, 8));
        mnLo = _mm_min_epi16(mnLo, _mm_srli_si128(mnLo, 4));
        mnLo = _mm_min_epi16(mnLo, _mm_srli_si128(mnLo, 2));
        const qint16 mn = static_cast<qint16>(_mm_extract_epi16(mnLo, 0));

        __m128i mxLo = _mm256_castsi256_si128(vmax);
        __m128i mxHi = _mm256_extracti128_si256(vmax, 1);
        mxLo = _mm_max_epi16(mxLo, mxHi);
        mxLo = _mm_max_epi16(mxLo, _mm_srli_si128(mxLo, 8));
        mxLo = _mm_max_epi16(mxLo, _mm_srli_si128(mxLo, 4));
        mxLo = _mm_max_epi16(mxLo, _mm_srli_si128(mxLo, 2));
        const qint16 mx = static_cast<qint16>(_mm_extract_epi16(mxLo, 0));

        const __m256i mnVec = _mm256_set1_epi16(mn);
        const __m256i mxVec = _mm256_set1_epi16(mx);

        // Locate first occurrence of mn and mx across the 4 vectors
        int minOff = 0;
        unsigned m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v0, mnVec)));
        if (m) { minOff = __builtin_ctz(m) >> 1; }
        else if ((m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v1, mnVec)))) != 0) { minOff = 16 + (__builtin_ctz(m) >> 1); }
        else if ((m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v2, mnVec)))) != 0) { minOff = 32 + (__builtin_ctz(m) >> 1); }
        else { m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v3, mnVec))); minOff = 48 + (__builtin_ctz(m) >> 1); }

        int maxOff = 0;
        m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v0, mxVec)));
        if (m) { maxOff = __builtin_ctz(m) >> 1; }
        else if ((m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v1, mxVec)))) != 0) { maxOff = 16 + (__builtin_ctz(m) >> 1); }
        else if ((m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v2, mxVec)))) != 0) { maxOff = 32 + (__builtin_ctz(m) >> 1); }
        else { m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(v3, mxVec))); maxOff = 48 + (__builtin_ctz(m) >> 1); }

        outMin = mn;
        outMinPt = blockStart + minOff;
        outMax = mx;
        outMaxPt = blockStart + maxOff;
        return;
    }

    qint16 mn = src[0];
    qint16 mx = mn;
    int minOff = 0;
    int maxOff = 0;
    qint64 s = mn;
    for (int k = 1; k < blkLen; ++k) {
        const qint16 v = src[k];
        s += v;
        if (v < mn) { mn = v; minOff = k; }
        if (v > mx) { mx = v; maxOff = k; }
    }
    outMin = mn;
    outMinPt = blockStart + minOff;
    outMax = mx;
    outMaxPt = blockStart + maxOff;
    outSum += s;
}
#endif

inline void blockPeak64(const qint16 *src, int blockStart, int blkLen,
                        qint16 &outMin, int &outMinPt,
                        qint16 &outMax, int &outMaxPt,
                        qint64 &outSum)
{
#if SCOPE_SIMD_X86_GCC
    if (blkLen == 64 && hasAvx2()) {
        blockPeak64_avx2(src, blockStart, blkLen, outMin, outMinPt, outMax, outMaxPt, outSum);
        return;
    }
#endif
    qint16 mn = src[0];
    qint16 mx = mn;
    int minOff = 0;
    int maxOff = 0;
    qint64 s = mn;
    for (int k = 1; k < blkLen; ++k) {
        const qint16 v = src[k];
        s += v;
        if (v < mn) { mn = v; minOff = k; }
        if (v > mx) { mx = v; maxOff = k; }
    }
    outMin = mn;
    outMinPt = blockStart + minOff;
    outMax = mx;
    outMaxPt = blockStart + maxOff;
    outSum += s;
}

// ---------------------------------------------------------------------------
// 5. int16 -> double linear conversion: dst[i] = src[i] * scale + offset
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2,fma")))
inline void convertI16ToDouble_avx2(const qint16 * __restrict src,
                                    double * __restrict dst,
                                    int n, double scale, double offset)
{
    const __m256d vScale = _mm256_set1_pd(scale);
    const __m256d vOff = _mm256_set1_pd(offset);
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        const __m128i raw8 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        const __m256i i32_8 = _mm256_cvtepi16_epi32(raw8);
        const __m128i lo4 = _mm256_castsi256_si128(i32_8);
        const __m128i hi4 = _mm256_extracti128_si256(i32_8, 1);
        const __m256d dLo = _mm256_fmadd_pd(_mm256_cvtepi32_pd(lo4), vScale, vOff);
        const __m256d dHi = _mm256_fmadd_pd(_mm256_cvtepi32_pd(hi4), vScale, vOff);
        _mm256_storeu_pd(dst + i, dLo);
        _mm256_storeu_pd(dst + i + 4, dHi);
    }
    for (; i < n; ++i)
        dst[i] = double(src[i]) * scale + offset;
}
#endif

inline void convertI16ToDouble(const qint16 * __restrict src,
                               double * __restrict dst,
                               int n, double scale, double offset)
{
    if (!src || !dst || n <= 0) return;
#if SCOPE_SIMD_X86_GCC
    if (n >= 16 && hasAvx2()) {
        convertI16ToDouble_avx2(src, dst, n, scale, offset);
        return;
    }
#endif
    for (int i = 0; i < n; ++i)
        dst[i] = double(src[i]) * scale + offset;
}

// ---------------------------------------------------------------------------
// 6. double min/max/sum/sumSq
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2,fma")))
inline void minMaxSumSumSqF64_avx2(const double *src, int n,
                                   double &outMin, double &outMax,
                                   double &outSum, double &outSumSq)
{
    int i = 0;
    __m256d vmin = _mm256_set1_pd(src[0]);
    __m256d vmax = vmin;
    __m256d vsum0 = _mm256_setzero_pd();
    __m256d vsum1 = _mm256_setzero_pd();
    __m256d vsq0 = _mm256_setzero_pd();
    __m256d vsq1 = _mm256_setzero_pd();
    for (; i + 8 <= n; i += 8) {
        const __m256d a = _mm256_loadu_pd(src + i);
        const __m256d b = _mm256_loadu_pd(src + i + 4);
        vmin = _mm256_min_pd(vmin, _mm256_min_pd(a, b));
        vmax = _mm256_max_pd(vmax, _mm256_max_pd(a, b));
        vsum0 = _mm256_add_pd(vsum0, a);
        vsum1 = _mm256_add_pd(vsum1, b);
        vsq0 = _mm256_fmadd_pd(a, a, vsq0);
        vsq1 = _mm256_fmadd_pd(b, b, vsq1);
    }
    vsum0 = _mm256_add_pd(vsum0, vsum1);
    vsq0 = _mm256_add_pd(vsq0, vsq1);
    double tMin[4], tMax[4], tSum[4], tSq[4];
    _mm256_storeu_pd(tMin, vmin);
    _mm256_storeu_pd(tMax, vmax);
    _mm256_storeu_pd(tSum, vsum0);
    _mm256_storeu_pd(tSq, vsq0);
    double mn = std::min(std::min(tMin[0], tMin[1]), std::min(tMin[2], tMin[3]));
    double mx = std::max(std::max(tMax[0], tMax[1]), std::max(tMax[2], tMax[3]));
    double sum = (tSum[0] + tSum[1]) + (tSum[2] + tSum[3]);
    double sq = (tSq[0] + tSq[1]) + (tSq[2] + tSq[3]);
    for (; i < n; ++i) {
        const double v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        sum += v;
        sq += v * v;
    }
    outMin = mn;
    outMax = mx;
    outSum = sum;
    outSumSq = sq;
}
#endif

inline void minMaxSumSumSqF64(const double *src, int n,
                              double &outMin, double &outMax,
                              double &outSum, double &outSumSq)
{
    if (!src || n <= 0) {
        outMin = outMax = outSum = outSumSq = 0.0;
        return;
    }
#if SCOPE_SIMD_X86_GCC
    if (n >= 16 && hasAvx2()) {
        minMaxSumSumSqF64_avx2(src, n, outMin, outMax, outSum, outSumSq);
        return;
    }
#endif
    double mn = src[0];
    double mx = mn;
    double s = 0.0;
    double sq = 0.0;
    for (int i = 0; i < n; ++i) {
        const double v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        s += v;
        sq += v * v;
    }
    outMin = mn;
    outMax = mx;
    outSum = s;
    outSumSq = sq;
}

// ---------------------------------------------------------------------------
// 7. Find first int16 index violating idle threshold (32-wide AVX2 + 8-wide SSE2)
//    + Dual-channel SPI active-CS edge skip + Differential int16 skip
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2")))
inline int findFirstBelowI16_avx2(const qint16 *src, int start, int n, qint16 thresh)
{
    const __m256i vThr = _mm256_set1_epi16(thresh);
    int i = start;
    for (; i + 32 <= n; i += 32) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i + 16));
        const __m256i c0 = _mm256_cmpgt_epi16(vThr, v0);
        const __m256i c1 = _mm256_cmpgt_epi16(vThr, v1);
        const __m256i any = _mm256_or_si256(c0, c1);
        if (!_mm256_testz_si256(any, any)) {
            const unsigned m0 = static_cast<unsigned>(_mm256_movemask_epi8(c0));
            if (m0) return i + (__builtin_ctz(m0) >> 1);
            const unsigned m1 = static_cast<unsigned>(_mm256_movemask_epi8(c1));
            return i + 16 + (__builtin_ctz(m1) >> 1);
        }
    }
    for (; i + 16 <= n; i += 16) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        const unsigned m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpgt_epi16(vThr, v)));
        if (m) return i + (__builtin_ctz(m) >> 1);
    }
    for (; i < n; ++i)
        if (src[i] < thresh) return i;
    return n;
}

__attribute__((target("sse2")))
inline int findFirstBelowI16_sse2(const qint16 *src, int start, int n, qint16 thresh)
{
    const __m128i vThr = _mm_set1_epi16(thresh);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        const unsigned m = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpgt_epi16(vThr, v)));
        if (m) return i + (__builtin_ctz(m) >> 1);
    }
    for (; i < n; ++i)
        if (src[i] < thresh) return i;
    return n;
}

__attribute__((target("avx2")))
inline int findFirstAboveI16_avx2(const qint16 *src, int start, int n, qint16 thresh)
{
    const __m256i vThr = _mm256_set1_epi16(thresh);
    int i = start;
    for (; i + 32 <= n; i += 32) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i + 16));
        const __m256i c0 = _mm256_cmpgt_epi16(v0, vThr);
        const __m256i c1 = _mm256_cmpgt_epi16(v1, vThr);
        const __m256i any = _mm256_or_si256(c0, c1);
        if (!_mm256_testz_si256(any, any)) {
            const unsigned m0 = static_cast<unsigned>(_mm256_movemask_epi8(c0));
            if (m0) return i + (__builtin_ctz(m0) >> 1);
            const unsigned m1 = static_cast<unsigned>(_mm256_movemask_epi8(c1));
            return i + 16 + (__builtin_ctz(m1) >> 1);
        }
    }
    for (; i + 16 <= n; i += 16) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        const unsigned m = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpgt_epi16(v, vThr)));
        if (m) return i + (__builtin_ctz(m) >> 1);
    }
    for (; i < n; ++i)
        if (src[i] > thresh) return i;
    return n;
}

__attribute__((target("sse2")))
inline int findFirstAboveI16_sse2(const qint16 *src, int start, int n, qint16 thresh)
{
    const __m128i vThr = _mm_set1_epi16(thresh);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        const unsigned m = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpgt_epi16(v, vThr)));
        if (m) return i + (__builtin_ctz(m) >> 1);
    }
    for (; i < n; ++i)
        if (src[i] > thresh) return i;
    return n;
}

// Dual-channel SPI active-transaction skip: finds first index where EITHER
// sclk violates (wantGe ? s >= thr : s <= thr) OR cs violates (wantGe ? c >= thr : c <= thr)
__attribute__((target("avx2")))
inline int findFirstSpiChangeI16_avx2(const qint16 *sclk, const qint16 *cs,
                                      int start, int n,
                                      bool sclkWantGe, qint16 sclkThr,
                                      bool csWantGe, qint16 csThr)
{
    const __m256i vSclkThr = _mm256_set1_epi16(sclkThr);
    const __m256i vCsThr   = _mm256_set1_epi16(csThr);
    int i = start;
    for (; i + 16 <= n; i += 16) {
        const __m256i vs = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(sclk + i));
        const __m256i vc = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(cs + i));
        const __m256i ms = sclkWantGe ? _mm256_cmpgt_epi16(vSclkThr, vs)
                                      : _mm256_cmpgt_epi16(vs, vSclkThr);
        const __m256i mc = csWantGe ? _mm256_cmpgt_epi16(vCsThr, vc)
                                    : _mm256_cmpgt_epi16(vc, vCsThr);
        const __m256i both = _mm256_or_si256(ms, mc);
        const unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(both));
        if (mask) return i + (__builtin_ctz(mask) >> 1);
    }
    for (; i < n; ++i) {
        const bool sViol = sclkWantGe ? (sclk[i] < sclkThr) : (sclk[i] > sclkThr);
        const bool cViol = csWantGe   ? (cs[i] < csThr)     : (cs[i] > csThr);
        if (sViol || cViol) return i;
    }
    return n;
}

__attribute__((target("sse2")))
inline int findFirstSpiChangeI16_sse2(const qint16 *sclk, const qint16 *cs,
                                      int start, int n,
                                      bool sclkWantGe, qint16 sclkThr,
                                      bool csWantGe, qint16 csThr)
{
    const __m128i vSclkThr = _mm_set1_epi16(sclkThr);
    const __m128i vCsThr   = _mm_set1_epi16(csThr);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m128i vs = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sclk + i));
        const __m128i vc = _mm_loadu_si128(reinterpret_cast<const __m128i *>(cs + i));
        const __m128i ms = sclkWantGe ? _mm_cmpgt_epi16(vSclkThr, vs)
                                      : _mm_cmpgt_epi16(vs, vSclkThr);
        const __m128i mc = csWantGe ? _mm_cmpgt_epi16(vCsThr, vc)
                                    : _mm_cmpgt_epi16(vc, vCsThr);
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(ms, mc)));
        if (mask) return i + (__builtin_ctz(mask) >> 1);
    }
    for (; i < n; ++i) {
        const bool sViol = sclkWantGe ? (sclk[i] < sclkThr) : (sclk[i] > sclkThr);
        const bool cViol = csWantGe   ? (cs[i] < csThr)     : (cs[i] > csThr);
        if (sViol || cViol) return i;
    }
    return n;
}

// Differential int16 skip (equal scale): checks int32(a[i]) - int32(b[i]) < thresh (or > thresh)
__attribute__((target("avx2")))
inline int findFirstDiffViolI16_avx2(const qint16 *a, const qint16 *b,
                                     int start, int n, bool wantGe, qint32 diffThr)
{
    const __m256i vThr = _mm256_set1_epi32(diffThr);
    int i = start;
    for (; i + 16 <= n; i += 16) {
        const __m128i aLo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i));
        const __m128i bLo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + i));
        const __m256i dLo = _mm256_sub_epi32(_mm256_cvtepi16_epi32(aLo), _mm256_cvtepi16_epi32(bLo));
        const __m256i cLo = wantGe ? _mm256_cmpgt_epi32(vThr, dLo) : _mm256_cmpgt_epi32(dLo, vThr);
        const __m128i aHi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i + 8));
        const __m128i bHi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + i + 8));
        const __m256i dHi = _mm256_sub_epi32(_mm256_cvtepi16_epi32(aHi), _mm256_cvtepi16_epi32(bHi));
        const __m256i cHi = wantGe ? _mm256_cmpgt_epi32(vThr, dHi) : _mm256_cmpgt_epi32(dHi, vThr);
        const __m256i any = _mm256_or_si256(cLo, cHi);
        if (!_mm256_testz_si256(any, any)) {
            const unsigned m0 = static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(cLo)));
            if (m0) return i + __builtin_ctz(m0);
            const unsigned m1 = static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(cHi)));
            return i + 8 + __builtin_ctz(m1);
        }
    }
    for (; i < n; ++i) {
        const qint32 d = qint32(a[i]) - qint32(b[i]);
        if (wantGe ? (d < diffThr) : (d > diffThr)) return i;
    }
    return n;
}

__attribute__((target("sse2")))
inline int findFirstDiffViolI16_sse2(const qint16 *a, const qint16 *b,
                                     int start, int n, bool wantGe, qint32 diffThr)
{
    const __m128i vThr = _mm_set1_epi32(diffThr);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i));
        const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + i));
        // Sign-extend int16 -> int32 using arithmetic shift right by 16
        const __m128i aLo = _mm_srai_epi32(_mm_unpacklo_epi16(va, va), 16);
        const __m128i bLo = _mm_srai_epi32(_mm_unpacklo_epi16(vb, vb), 16);
        const __m128i dLo = _mm_sub_epi32(aLo, bLo);
        const __m128i cLo = wantGe ? _mm_cmpgt_epi32(vThr, dLo) : _mm_cmpgt_epi32(dLo, vThr);
        const unsigned m0 = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(cLo)));
        if (m0) return i + __builtin_ctz(m0);
        const __m128i aHi = _mm_srai_epi32(_mm_unpackhi_epi16(va, va), 16);
        const __m128i bHi = _mm_srai_epi32(_mm_unpackhi_epi16(vb, vb), 16);
        const __m128i dHi = _mm_sub_epi32(aHi, bHi);
        const __m128i cHi = wantGe ? _mm_cmpgt_epi32(vThr, dHi) : _mm_cmpgt_epi32(dHi, vThr);
        const unsigned m1 = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(cHi)));
        if (m1) return i + 4 + __builtin_ctz(m1);
    }
    for (; i < n; ++i) {
        const qint32 d = qint32(a[i]) - qint32(b[i]);
        if (wantGe ? (d < diffThr) : (d > diffThr)) return i;
    }
    return n;
}

// General unequal-scale differential skip in AVX2 double (8 samples/iter, 100% exact!)
__attribute__((target("avx2,fma")))
inline int findFirstScaledDiffViolI16_avx2(const qint16 *a, const qint16 *b,
                                           int start, int n,
                                           double scaleA, double scaleB, double netOffset,
                                           bool wantGe, double vThr)
{
    const __m256d vSA = _mm256_set1_pd(scaleA);
    const __m256d vSB = _mm256_set1_pd(scaleB);
    const __m256d vOff = _mm256_set1_pd(netOffset);
    const __m256d vT = _mm256_set1_pd(vThr);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m128i ra = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i));
        const __m128i rb = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + i));
        const __m256i ia = _mm256_cvtepi16_epi32(ra);
        const __m256i ib = _mm256_cvtepi16_epi32(rb);

        const __m256d da0 = _mm256_cvtepi32_pd(_mm256_castsi256_si128(ia));
        const __m256d db0 = _mm256_cvtepi32_pd(_mm256_castsi256_si128(ib));
        const __m256d v0 = _mm256_fnmadd_pd(db0, vSB, _mm256_fmadd_pd(da0, vSA, vOff));
        const __m256d c0 = wantGe ? _mm256_cmp_pd(v0, vT, _CMP_LT_OQ)
                                  : _mm256_cmp_pd(v0, vT, _CMP_GT_OQ);
        const unsigned m0 = static_cast<unsigned>(_mm256_movemask_pd(c0));
        if (m0) return i + __builtin_ctz(m0);

        const __m256d da1 = _mm256_cvtepi32_pd(_mm256_extracti128_si256(ia, 1));
        const __m256d db1 = _mm256_cvtepi32_pd(_mm256_extracti128_si256(ib, 1));
        const __m256d v1 = _mm256_fnmadd_pd(db1, vSB, _mm256_fmadd_pd(da1, vSA, vOff));
        const __m256d c1 = wantGe ? _mm256_cmp_pd(v1, vT, _CMP_LT_OQ)
                                  : _mm256_cmp_pd(v1, vT, _CMP_GT_OQ);
        const unsigned m1 = static_cast<unsigned>(_mm256_movemask_pd(c1));
        if (m1) return i + 4 + __builtin_ctz(m1);
    }
    for (; i < n; ++i) {
        const double v = double(a[i]) * scaleA - double(b[i]) * scaleB + netOffset;
        if (wantGe ? (v < vThr) : (v > vThr)) return i;
    }
    return n;
}
#endif

inline int findFirstBelowI16(const qint16 *src, int start, int n, qint16 thresh)
{
#if SCOPE_SIMD_X86_GCC
    if (n - start >= 32 && hasAvx2())
        return findFirstBelowI16_avx2(src, start, n, thresh);
#if defined(__x86_64__)
    if (n - start >= 16)
        return findFirstBelowI16_sse2(src, start, n, thresh);
#endif
#endif
    for (int i = start; i < n; ++i)
        if (src[i] < thresh) return i;
    return n;
}

inline int findFirstAboveI16(const qint16 *src, int start, int n, qint16 thresh)
{
#if SCOPE_SIMD_X86_GCC
    if (n - start >= 32 && hasAvx2())
        return findFirstAboveI16_avx2(src, start, n, thresh);
#if defined(__x86_64__)
    if (n - start >= 16)
        return findFirstAboveI16_sse2(src, start, n, thresh);
#endif
#endif
    for (int i = start; i < n; ++i)
        if (src[i] > thresh) return i;
    return n;
}

inline int findFirstSpiChangeI16(const qint16 *sclk, const qint16 *cs,
                                 int start, int n,
                                 bool sclkWantGe, qint16 sclkThr,
                                 bool csWantGe, qint16 csThr)
{
#if SCOPE_SIMD_X86_GCC
    if (n - start >= 32 && hasAvx2())
        return findFirstSpiChangeI16_avx2(sclk, cs, start, n, sclkWantGe, sclkThr, csWantGe, csThr);
#if defined(__x86_64__)
    if (n - start >= 16)
        return findFirstSpiChangeI16_sse2(sclk, cs, start, n, sclkWantGe, sclkThr, csWantGe, csThr);
#endif
#endif
    for (int i = start; i < n; ++i) {
        const bool sViol = sclkWantGe ? (sclk[i] < sclkThr) : (sclk[i] > sclkThr);
        const bool cViol = csWantGe   ? (cs[i] < csThr)     : (cs[i] > csThr);
        if (sViol || cViol) return i;
    }
    return n;
}

inline int findFirstDiffViolI16(const qint16 *a, const qint16 *b,
                                int start, int n, bool wantGe, qint32 diffThr)
{
#if SCOPE_SIMD_X86_GCC
    if (n - start >= 32 && hasAvx2())
        return findFirstDiffViolI16_avx2(a, b, start, n, wantGe, diffThr);
#if defined(__x86_64__)
    if (n - start >= 16)
        return findFirstDiffViolI16_sse2(a, b, start, n, wantGe, diffThr);
#endif
#endif
    for (int i = start; i < n; ++i) {
        const qint32 d = qint32(a[i]) - qint32(b[i]);
        if (wantGe ? (d < diffThr) : (d > diffThr)) return i;
    }
    return n;
}

inline int findFirstScaledDiffViolI16(const qint16 *a, const qint16 *b,
                                      int start, int n,
                                      double scaleA, double scaleB, double netOffset,
                                      bool wantGe, double vThr)
{
#if SCOPE_SIMD_X86_GCC
    if (n - start >= 16 && hasAvx2())
        return findFirstScaledDiffViolI16_avx2(a, b, start, n, scaleA, scaleB, netOffset, wantGe, vThr);
#endif
    for (int i = start; i < n; ++i) {
        const double v = double(a[i]) * scaleA - double(b[i]) * scaleB + netOffset;
        if (wantGe ? (v < vThr) : (v > vThr)) return i;
    }
    return n;
}

// ---------------------------------------------------------------------------
// 8. int16 continuity block check (checks 16 samples at once for clean interior block)
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2")))
inline bool continuityCheckBlock16_avx2(const qint16 *p, qint32 stepThInt, qint32 slopeThInt,
                                        bool checkSlope, bool checkFlat,
                                        qint16 &chunkMin, qint16 &chunkMax,
                                        qint32 &maxAbsD1, qint32 &maxAbsE2)
{
    // p points to sample i (>= 2); loads p[0..15], p[-1..14], p[-2..13]
    const __m256i cur = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p));
    const __m256i prev1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p - 1));

    // Check d1 = cur - prev1 in 32-bit to avoid any int16 overflow!
    const __m128i curLo = _mm256_castsi256_si128(cur);
    const __m128i curHi = _mm256_extracti128_si256(cur, 1);
    const __m128i p1Lo = _mm256_castsi256_si128(prev1);
    const __m128i p1Hi = _mm256_extracti128_si256(prev1, 1);

    const __m256i cLo32 = _mm256_cvtepi16_epi32(curLo);
    const __m256i cHi32 = _mm256_cvtepi16_epi32(curHi);
    const __m256i p1Lo32 = _mm256_cvtepi16_epi32(p1Lo);
    const __m256i p1Hi32 = _mm256_cvtepi16_epi32(p1Hi);

    const __m256i d1Lo = _mm256_sub_epi32(cLo32, p1Lo32);
    const __m256i d1Hi = _mm256_sub_epi32(cHi32, p1Hi32);
    const __m256i ad1Lo = _mm256_abs_epi32(d1Lo);
    const __m256i ad1Hi = _mm256_abs_epi32(d1Hi);

    const __m256i vStepTh = _mm256_set1_epi32(stepThInt);
    const __m256i stepHit = _mm256_or_si256(_mm256_cmpgt_epi32(ad1Lo, vStepTh),
                                            _mm256_cmpgt_epi32(ad1Hi, vStepTh));
    if (!_mm256_testz_si256(stepHit, stepHit)) return false;

    // Flatline check: if checkFlat, require NO sample equals its predecessor (d1 != 0)
    // OR even better: if ANY 16-sample block has all cur != prev1, flatRun resets to 1 on every sample!
    if (checkFlat) {
        const __m256i eqPrev = _mm256_cmpeq_epi16(cur, prev1);
        if (!_mm256_testz_si256(eqPrev, eqPrev)) return false;
    }

    const __m256i prev2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p - 2));
    const __m256i p2Lo32 = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(prev2));
    const __m256i p2Hi32 = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(prev2, 1));
    // e2 = (cur - prev1) - (prev1 - prev2) = d1 - (prev1 - prev2)
    const __m256i e2Lo = _mm256_sub_epi32(d1Lo, _mm256_sub_epi32(p1Lo32, p2Lo32));
    const __m256i e2Hi = _mm256_sub_epi32(d1Hi, _mm256_sub_epi32(p1Hi32, p2Hi32));
    const __m256i ae2Lo = _mm256_abs_epi32(e2Lo);
    const __m256i ae2Hi = _mm256_abs_epi32(e2Hi);
    if (checkSlope) {
        const __m256i vSlopeTh = _mm256_set1_epi32(slopeThInt);
        const __m256i slopeHit = _mm256_or_si256(_mm256_cmpgt_epi32(ae2Lo, vSlopeTh),
                                                 _mm256_cmpgt_epi32(ae2Hi, vSlopeTh));
        if (!_mm256_testz_si256(slopeHit, slopeHit)) return false;
    }
    const __m256i ae2Max = _mm256_max_epi32(ae2Lo, ae2Hi);

    // Update min/max/maxAbsD1/maxAbsE2
    __m128i mn = _mm_min_epi16(curLo, curHi);
    mn = _mm_min_epi16(mn, _mm_srli_si128(mn, 8));
    mn = _mm_min_epi16(mn, _mm_srli_si128(mn, 4));
    mn = _mm_min_epi16(mn, _mm_srli_si128(mn, 2));
    const qint16 blkMn = static_cast<qint16>(_mm_extract_epi16(mn, 0));
    if (blkMn < chunkMin) chunkMin = blkMn;

    __m128i mx = _mm_max_epi16(curLo, curHi);
    mx = _mm_max_epi16(mx, _mm_srli_si128(mx, 8));
    mx = _mm_max_epi16(mx, _mm_srli_si128(mx, 4));
    mx = _mm_max_epi16(mx, _mm_srli_si128(mx, 2));
    const qint16 blkMx = static_cast<qint16>(_mm_extract_epi16(mx, 0));
    if (blkMx > chunkMax) chunkMax = blkMx;

    const __m256i ad1Max = _mm256_max_epi32(ad1Lo, ad1Hi);
    __m128i d1m = _mm_max_epi32(_mm256_castsi256_si128(ad1Max), _mm256_extracti128_si256(ad1Max, 1));
    d1m = _mm_max_epi32(d1m, _mm_srli_si128(d1m, 8));
    d1m = _mm_max_epi32(d1m, _mm_srli_si128(d1m, 4));
    const qint32 blkD1 = _mm_cvtsi128_si32(d1m);
    if (blkD1 > maxAbsD1) maxAbsD1 = blkD1;

    __m128i e2m = _mm_max_epi32(_mm256_castsi256_si128(ae2Max), _mm256_extracti128_si256(ae2Max, 1));
    e2m = _mm_max_epi32(e2m, _mm_srli_si128(e2m, 8));
    e2m = _mm_max_epi32(e2m, _mm_srli_si128(e2m, 4));
    const qint32 blkE2 = _mm_cvtsi128_si32(e2m);
    if (blkE2 > maxAbsE2) maxAbsE2 = blkE2;
    return true;
}
#endif

// ---------------------------------------------------------------------------
// 9. AVX2 100-bin histogram on double[] (4-way unrolled to kill store-forwarding stalls)
// ---------------------------------------------------------------------------
#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2,fma")))
inline void histogram100F64_avx2(const double * __restrict src, int n,
                                double minV, double invSpan, int * __restrict histOut)
{
    int h0[100] = {};
    int h1[100] = {};
    int h2[100] = {};
    int h3[100] = {};
    const __m256d vMin = _mm256_set1_pd(minV);
    const __m256d vScale = _mm256_set1_pd(invSpan);
    const __m128i vZero = _mm_setzero_si128();
    const __m128i vMax = _mm_set1_epi32(99);

    int i = 0;
    for (; i + 4 <= n; i += 4) {
        const __m256d v = _mm256_loadu_pd(src + i);
        const __m256d scaled = _mm256_mul_pd(_mm256_sub_pd(v, vMin), vScale);
        __m128i idx = _mm256_cvttpd_epi32(scaled);
        idx = _mm_max_epi32(vZero, _mm_min_epi32(vMax, idx));
#if defined(__x86_64__)
        const uint64_t lo = static_cast<uint64_t>(_mm_cvtsi128_si64(idx));
        const uint64_t hi = static_cast<uint64_t>(_mm_extract_epi64(idx, 1));
        ++h0[lo & 0xFFFFFFFFu];
        ++h1[lo >> 32];
        ++h2[hi & 0xFFFFFFFFu];
        ++h3[hi >> 32];
#else
        ++h0[static_cast<unsigned>(_mm_cvtsi128_si32(idx))];
        ++h1[static_cast<unsigned>(_mm_extract_epi32(idx, 1))];
        ++h2[static_cast<unsigned>(_mm_extract_epi32(idx, 2))];
        ++h3[static_cast<unsigned>(_mm_extract_epi32(idx, 3))];
#endif
    }
    for (; i < n; ++i) {
        int b = static_cast<int>((src[i] - minV) * invSpan);
        if (b < 0) b = 0;
        else if (b >= 100) b = 99;
        ++h0[b];
    }
    for (int b = 0; b < 100; ++b)
        histOut[b] = h0[b] + h1[b] + h2[b] + h3[b];
}

__attribute__((target("avx2")))
inline int findFirstGeF64_avx2(const double *src, int start, int n, double thresh)
{
    const __m256d vThr = _mm256_set1_pd(thresh);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m256d a = _mm256_loadu_pd(src + i);
        const __m256d b = _mm256_loadu_pd(src + i + 4);
        const int m0 = _mm256_movemask_pd(_mm256_cmp_pd(a, vThr, _CMP_GE_OQ));
        if (m0) return i + __builtin_ctz(static_cast<unsigned>(m0));
        const int m1 = _mm256_movemask_pd(_mm256_cmp_pd(b, vThr, _CMP_GE_OQ));
        if (m1) return i + 4 + __builtin_ctz(static_cast<unsigned>(m1));
    }
    for (; i < n; ++i)
        if (src[i] >= thresh) return i;
    return n;
}

__attribute__((target("avx2")))
inline int findFirstLeF64_avx2(const double *src, int start, int n, double thresh)
{
    const __m256d vThr = _mm256_set1_pd(thresh);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m256d a = _mm256_loadu_pd(src + i);
        const __m256d b = _mm256_loadu_pd(src + i + 4);
        const int m0 = _mm256_movemask_pd(_mm256_cmp_pd(a, vThr, _CMP_LE_OQ));
        if (m0) return i + __builtin_ctz(static_cast<unsigned>(m0));
        const int m1 = _mm256_movemask_pd(_mm256_cmp_pd(b, vThr, _CMP_LE_OQ));
        if (m1) return i + 4 + __builtin_ctz(static_cast<unsigned>(m1));
    }
    for (; i < n; ++i)
        if (src[i] <= thresh) return i;
    return n;
}

__attribute__((target("avx2")))
inline int findFirstOutsideOpenRangeF64_avx2(const double *src, int start, int n,
                                             double loBound, double hiBound)
{
    const __m256d vLo = _mm256_set1_pd(loBound);
    const __m256d vHi = _mm256_set1_pd(hiBound);
    int i = start;
    for (; i + 8 <= n; i += 8) {
        const __m256d a = _mm256_loadu_pd(src + i);
        const __m256d b = _mm256_loadu_pd(src + i + 4);
        const __m256d oa = _mm256_or_pd(_mm256_cmp_pd(a, vLo, _CMP_LE_OQ),
                                        _mm256_cmp_pd(a, vHi, _CMP_GE_OQ));
        const int m0 = _mm256_movemask_pd(oa);
        if (m0) return i + __builtin_ctz(static_cast<unsigned>(m0));
        const __m256d ob = _mm256_or_pd(_mm256_cmp_pd(b, vLo, _CMP_LE_OQ),
                                        _mm256_cmp_pd(b, vHi, _CMP_GE_OQ));
        const int m1 = _mm256_movemask_pd(ob);
        if (m1) return i + 4 + __builtin_ctz(static_cast<unsigned>(m1));
    }
    for (; i < n; ++i) {
        const double v = src[i];
        if (v <= loBound || v >= hiBound) return i;
    }
    return n;
}

// Fast AVX2 batch min/max bucketing for mid-zoom SMB replay (zero per-bucket div/mod/dispatch)
__attribute__((target("avx2")))
inline void reduceMinMaxI16_avx2(const qint16 *p, quint32 len, qint16 &outMn, qint16 &outMx)
{
    quint32 k = 0;
    if (len >= 16u) {
        __m256i vmin = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p));
        __m256i vmax = vmin;
        for (k = 16u; k + 16u <= len; k += 16u) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + k));
            vmin = _mm256_min_epi16(vmin, v);
            vmax = _mm256_max_epi16(vmax, v);
        }
        __m128i mnLo = _mm_min_epi16(_mm256_castsi256_si128(vmin), _mm256_extracti128_si256(vmin, 1));
        mnLo = _mm_min_epi16(mnLo, _mm_srli_si128(mnLo, 8));
        mnLo = _mm_min_epi16(mnLo, _mm_srli_si128(mnLo, 4));
        mnLo = _mm_min_epi16(mnLo, _mm_srli_si128(mnLo, 2));
        qint16 mn = static_cast<qint16>(_mm_extract_epi16(mnLo, 0));

        __m128i mxLo = _mm_max_epi16(_mm256_castsi256_si128(vmax), _mm256_extracti128_si256(vmax, 1));
        mxLo = _mm_max_epi16(mxLo, _mm_srli_si128(mxLo, 8));
        mxLo = _mm_max_epi16(mxLo, _mm_srli_si128(mxLo, 4));
        mxLo = _mm_max_epi16(mxLo, _mm_srli_si128(mxLo, 2));
        qint16 mx = static_cast<qint16>(_mm_extract_epi16(mxLo, 0));

        for (; k < len; ++k) {
            const qint16 v = p[k];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        outMn = mn;
        outMx = mx;
    } else {
        qint16 mn = p[0], mx = p[0];
        for (k = 1u; k < len; ++k) {
            const qint16 v = p[k];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        outMn = mn;
        outMx = mx;
    }
}

__attribute__((target("avx2")))
inline void foldBucketsI16_avx2(const qint16 * __restrict src, quint32 relStart, quint32 count,
                                quint32 bucketPts, qint16 * __restrict dstPairs)
{
    quint32 i = 0;
    quint32 b = relStart / bucketPts;
    const quint32 firstInB = relStart % bucketPts;

    if (firstInB != 0u) {
        const quint32 chunk = std::min(count, bucketPts - firstInB);
        qint16 mn = 0, mx = 0;
        reduceMinMaxI16_avx2(src, chunk, mn, mx);
        if (mn < dstPairs[b * 2u]) dstPairs[b * 2u] = mn;
        if (mx > dstPairs[b * 2u + 1u]) dstPairs[b * 2u + 1u] = mx;
        i += chunk;
        if (firstInB + chunk == bucketPts) ++b;
    }

    while (i + bucketPts <= count) {
        qint16 mn = 0, mx = 0;
        reduceMinMaxI16_avx2(src + i, bucketPts, mn, mx);
        if (mn < dstPairs[b * 2u]) dstPairs[b * 2u] = mn;
        if (mx > dstPairs[b * 2u + 1u]) dstPairs[b * 2u + 1u] = mx;
        i += bucketPts;
        ++b;
    }

    if (i < count) {
        qint16 mn = 0, mx = 0;
        reduceMinMaxI16_avx2(src + i, count - i, mn, mx);
        if (mn < dstPairs[b * 2u]) dstPairs[b * 2u] = mn;
        if (mx > dstPairs[b * 2u + 1u]) dstPairs[b * 2u + 1u] = mx;
    }
}

// Single-pass fused AVX2 Average-mode kernels directly from int16 raw (eliminates temp QVector<double>!)
__attribute__((target("avx2,fma")))
inline void avgAccumDirectI16_avx2(const qint16 * __restrict raw,
                                   float * __restrict frame,
                                   double * __restrict avgSum,
                                   double * __restrict outProc,
                                   int n, double scale, double offset, double invCount,
                                   int mode) // 0=init, 1=add, 2=evict-and-add
{
    const __m256d vScale = _mm256_set1_pd(scale);
    const __m256d vOff = _mm256_set1_pd(offset);
    const __m256d vInv = _mm256_set1_pd(invCount);
    int i = 0;
    if (mode == 0) {
        for (; i + 8 <= n; i += 8) {
            const __m128i raw8 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(raw + i));
            const __m256i i32_8 = _mm256_cvtepi16_epi32(raw8);
            const __m256d dLo = _mm256_fmadd_pd(_mm256_cvtepi32_pd(_mm256_castsi256_si128(i32_8)), vScale, vOff);
            const __m256d dHi = _mm256_fmadd_pd(_mm256_cvtepi32_pd(_mm256_extracti128_si256(i32_8, 1)), vScale, vOff);
            const __m128 fLo = _mm256_cvtpd_ps(dLo);
            const __m128 fHi = _mm256_cvtpd_ps(dHi);
            _mm_storeu_ps(frame + i, fLo);
            _mm_storeu_ps(frame + i + 4, fHi);
            const __m256d sLo = _mm256_cvtps_pd(fLo);
            const __m256d sHi = _mm256_cvtps_pd(fHi);
            _mm256_storeu_pd(avgSum + i, sLo);
            _mm256_storeu_pd(avgSum + i + 4, sHi);
            _mm256_storeu_pd(outProc + i, _mm256_mul_pd(sLo, vInv));
            _mm256_storeu_pd(outProc + i + 4, _mm256_mul_pd(sHi, vInv));
        }
        for (; i < n; ++i) {
            const float nv = static_cast<float>(double(raw[i]) * scale + offset);
            frame[i] = nv;
            avgSum[i] = double(nv);
            outProc[i] = double(nv) * invCount;
        }
    } else if (mode == 1) {
        for (; i + 8 <= n; i += 8) {
            const __m128i raw8 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(raw + i));
            const __m256i i32_8 = _mm256_cvtepi16_epi32(raw8);
            const __m256d dLo = _mm256_fmadd_pd(_mm256_cvtepi32_pd(_mm256_castsi256_si128(i32_8)), vScale, vOff);
            const __m256d dHi = _mm256_fmadd_pd(_mm256_cvtepi32_pd(_mm256_extracti128_si256(i32_8, 1)), vScale, vOff);
            const __m128 fLo = _mm256_cvtpd_ps(dLo);
            const __m128 fHi = _mm256_cvtpd_ps(dHi);
            _mm_storeu_ps(frame + i, fLo);
            _mm_storeu_ps(frame + i + 4, fHi);
            const __m256d sLo = _mm256_add_pd(_mm256_loadu_pd(avgSum + i), _mm256_cvtps_pd(fLo));
            const __m256d sHi = _mm256_add_pd(_mm256_loadu_pd(avgSum + i + 4), _mm256_cvtps_pd(fHi));
            _mm256_storeu_pd(avgSum + i, sLo);
            _mm256_storeu_pd(avgSum + i + 4, sHi);
            _mm256_storeu_pd(outProc + i, _mm256_mul_pd(sLo, vInv));
            _mm256_storeu_pd(outProc + i + 4, _mm256_mul_pd(sHi, vInv));
        }
        for (; i < n; ++i) {
            const float nv = static_cast<float>(double(raw[i]) * scale + offset);
            frame[i] = nv;
            const double s = avgSum[i] + double(nv);
            avgSum[i] = s;
            outProc[i] = s * invCount;
        }
    } else {
        for (; i + 8 <= n; i += 8) {
            const __m128i raw8 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(raw + i));
            const __m256i i32_8 = _mm256_cvtepi16_epi32(raw8);
            const __m256d dLo = _mm256_fmadd_pd(_mm256_cvtepi32_pd(_mm256_castsi256_si128(i32_8)), vScale, vOff);
            const __m256d dHi = _mm256_fmadd_pd(_mm256_cvtepi32_pd(_mm256_extracti128_si256(i32_8, 1)), vScale, vOff);
            const __m128 fLo = _mm256_cvtpd_ps(dLo);
            const __m128 fHi = _mm256_cvtpd_ps(dHi);
            const __m256d oldLo = _mm256_cvtps_pd(_mm_loadu_ps(frame + i));
            const __m256d oldHi = _mm256_cvtps_pd(_mm_loadu_ps(frame + i + 4));
            _mm_storeu_ps(frame + i, fLo);
            _mm_storeu_ps(frame + i + 4, fHi);
            const __m256d sLo = _mm256_add_pd(_mm256_loadu_pd(avgSum + i), _mm256_sub_pd(_mm256_cvtps_pd(fLo), oldLo));
            const __m256d sHi = _mm256_add_pd(_mm256_loadu_pd(avgSum + i + 4), _mm256_sub_pd(_mm256_cvtps_pd(fHi), oldHi));
            _mm256_storeu_pd(avgSum + i, sLo);
            _mm256_storeu_pd(avgSum + i + 4, sHi);
            _mm256_storeu_pd(outProc + i, _mm256_mul_pd(sLo, vInv));
            _mm256_storeu_pd(outProc + i + 4, _mm256_mul_pd(sHi, vInv));
        }
        for (; i < n; ++i) {
            const float nv = static_cast<float>(double(raw[i]) * scale + offset);
            const double s = avgSum[i] + (double(nv) - double(frame[i]));
            frame[i] = nv;
            avgSum[i] = s;
            outProc[i] = s * invCount;
        }
    }
}
#endif

inline void histogram100F64(const double * __restrict src, int n,
                            double minV, double invSpan, int * __restrict histOut)
{
#if SCOPE_SIMD_X86_GCC
    if (n >= 64 && hasAvx2()) {
        histogram100F64_avx2(src, n, minV, invSpan, histOut);
        return;
    }
#endif
    for (int b = 0; b < 100; ++b) histOut[b] = 0;
    for (int i = 0; i < n; ++i) {
        int b = static_cast<int>((src[i] - minV) * invSpan);
        if (b < 0) b = 0;
        else if (b >= 100) b = 99;
        ++histOut[b];
    }
}

inline int findFirstGeF64(const double *src, int start, int n, double thresh)
{
#if SCOPE_SIMD_X86_GCC
    if (n - start >= 16 && hasAvx2())
        return findFirstGeF64_avx2(src, start, n, thresh);
#endif
    for (int i = start; i < n; ++i)
        if (src[i] >= thresh) return i;
    return n;
}

inline int findFirstLeF64(const double *src, int start, int n, double thresh)
{
#if SCOPE_SIMD_X86_GCC
    if (n - start >= 16 && hasAvx2())
        return findFirstLeF64_avx2(src, start, n, thresh);
#endif
    for (int i = start; i < n; ++i)
        if (src[i] <= thresh) return i;
    return n;
}

inline void foldBucketsI16(const qint16 * __restrict src, quint32 relStart, quint32 count,
                           quint32 bucketPts, qint16 * __restrict dstPairs)
{
    if (!src || !dstPairs || count == 0u || bucketPts == 0u) return;
#if SCOPE_SIMD_X86_GCC
    if (bucketPts >= 16u && hasAvx2()) {
        foldBucketsI16_avx2(src, relStart, count, bucketPts, dstPairs);
        return;
    }
#endif
    quint32 i = 0;
    quint32 b = relStart / bucketPts;
    quint32 inB = relStart % bucketPts;
    while (i < count) {
        const quint32 chunk = std::min(count - i, bucketPts - inB);
        qint16 mn = src[i], mx = src[i];
        for (quint32 k = 1u; k < chunk; ++k) {
            const qint16 v = src[i + k];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        if (mn < dstPairs[b * 2u]) dstPairs[b * 2u] = mn;
        if (mx > dstPairs[b * 2u + 1u]) dstPairs[b * 2u + 1u] = mx;
        i += chunk;
        inB += chunk;
        if (inB == bucketPts) { inB = 0; ++b; }
    }
}

inline void avgAccumDirectI16(const qint16 * __restrict raw,
                              float * __restrict frame,
                              double * __restrict avgSum,
                              double * __restrict outProc,
                              int n, double scale, double offset, double invCount,
                              int mode)
{
    if (!raw || !frame || !avgSum || !outProc || n <= 0) return;
#if SCOPE_SIMD_X86_GCC
    if (n >= 16 && hasAvx2()) {
        avgAccumDirectI16_avx2(raw, frame, avgSum, outProc, n, scale, offset, invCount, mode);
        return;
    }
#endif
    if (mode == 0) {
        for (int i = 0; i < n; ++i) {
            const float nv = static_cast<float>(double(raw[i]) * scale + offset);
            frame[i] = nv;
            avgSum[i] = double(nv);
            outProc[i] = double(nv) * invCount;
        }
    } else if (mode == 1) {
        for (int i = 0; i < n; ++i) {
            const float nv = static_cast<float>(double(raw[i]) * scale + offset);
            frame[i] = nv;
            const double s = avgSum[i] + double(nv);
            avgSum[i] = s;
            outProc[i] = s * invCount;
        }
    } else {
        for (int i = 0; i < n; ++i) {
            const float nv = static_cast<float>(double(raw[i]) * scale + offset);
            const double s = avgSum[i] + (double(nv) - double(frame[i]));
            frame[i] = nv;
            avgSum[i] = s;
            outProc[i] = s * invCount;
        }
    }
}

} // namespace ScopeSimd

#endif // SCOPE_SIMD_H
