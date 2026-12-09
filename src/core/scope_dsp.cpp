#include "scope_dsp.h"
#include "scope_simd.h"
#include "voltageconverter.h"

#include <QMutex>
#include <QMutexLocker>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;

inline double interpCrossing(double v0, double v1, double threshold, int idx0)
{
    const double denom = v1 - v0;
    const double frac = (std::abs(denom) > 1e-12) ? qBound(0.0, (threshold - v0) / denom, 1.0) : 0.0;
    return double(idx0) + frac;
}

// ---------------------------------------------------------------------------
// Cached FFT Window Tables (eliminates 64K-262K std::cos() calls per FFT)
// ---------------------------------------------------------------------------
struct CachedWindow {
    std::vector<double> weights;
    double winSum = 0.0;
};

std::shared_ptr<const CachedWindow> getCachedWindow(FftWindow win, int n)
{
    const uint64_t key = (uint64_t(static_cast<int>(win)) << 32) | uint64_t(uint32_t(n));
    static QMutex s_winMutex;
    static std::unordered_map<uint64_t, std::shared_ptr<const CachedWindow>> s_winCache;
    {
        QMutexLocker lock(&s_winMutex);
        auto it = s_winCache.find(key);
        if (it != s_winCache.end()) return it->second;
    }

    auto cw = std::make_shared<CachedWindow>();
    cw->weights.resize(static_cast<size_t>(n));
    double sum = 0.0;
    if (n <= 1 || win == FftWindow::Rectangular) {
        std::fill(cw->weights.begin(), cw->weights.end(), 1.0);
        sum = double(n);
    } else {
        const double step = 2.0 * kPi / double(n - 1);
        double *wPtr = cw->weights.data();
        switch (win) {
        case FftWindow::Hann:
            for (int i = 0; i < n; ++i) {
                const double w = 0.5 * (1.0 - std::cos(step * double(i)));
                wPtr[i] = w;
                sum += w;
            }
            break;
        case FftWindow::Hamming:
            for (int i = 0; i < n; ++i) {
                const double w = 0.54 - 0.46 * std::cos(step * double(i));
                wPtr[i] = w;
                sum += w;
            }
            break;
        case FftWindow::Blackman:
            for (int i = 0; i < n; ++i) {
                const double c1 = std::cos(step * double(i));
                const double c2 = 2.0 * c1 * c1 - 1.0;
                const double w = 0.42 - 0.5 * c1 + 0.08 * c2;
                wPtr[i] = w;
                sum += w;
            }
            break;
        case FftWindow::FlatTop:
            for (int i = 0; i < n; ++i) {
                const double c1 = std::cos(step * double(i));
                const double c2 = 2.0 * c1 * c1 - 1.0;
                const double c3 = 4.0 * c1 * c1 * c1 - 3.0 * c1;
                const double c4 = 2.0 * c2 * c2 - 1.0;
                const double w = 0.21557895 - 0.41663158 * c1 + 0.277263158 * c2
                               - 0.083578947 * c3 + 0.006947368 * c4;
                wPtr[i] = w;
                sum += w;
            }
            break;
        case FftWindow::Rectangular:
        default:
            std::fill(cw->weights.begin(), cw->weights.end(), 1.0);
            sum = double(n);
            break;
        }
    }
    cw->winSum = sum;

    QMutexLocker lock(&s_winMutex);
    if (s_winCache.size() > 64) s_winCache.clear();
    auto &slot = s_winCache[key];
    if (!slot) slot = cw;
    return slot;
}

// ---------------------------------------------------------------------------
// Cached Real-to-Complex Radix-4/Radix-2 FFT Plan (with AVX2+FMA butterflies)
// ---------------------------------------------------------------------------
struct R2CFftPlan {
    int realN = 0;
    int halfN = 0; // M = N / 2
    bool firstStageRadix2 = false;
    std::vector<int> bitRev;
    // Per Radix-4 stage (quarter q): contiguous twiddle arrays of length q
    struct Radix4Stage {
        int q = 0;
        std::vector<double> w1Re, w1Im; // W_{4q}^{j}
        std::vector<double> w2Re, w2Im; // W_{4q}^{2j}
        std::vector<double> w3Re, w3Im; // W_{4q}^{3j}
    };
    std::vector<Radix4Stage> r4Stages;
    // Unpack twiddles W_N^k for k = 0 .. M/2
    std::vector<double> unpackCos;
    std::vector<double> unpackSin;
};

std::shared_ptr<const R2CFftPlan> getR2CFftPlan(int realN)
{
    static QMutex s_planMutex;
    static std::unordered_map<int, std::shared_ptr<const R2CFftPlan>> s_planCache;
    {
        QMutexLocker lock(&s_planMutex);
        auto it = s_planCache.find(realN);
        if (it != s_planCache.end()) return it->second;
    }

    auto plan = std::make_shared<R2CFftPlan>();
    plan->realN = realN;
    const int M = realN >> 1;
    plan->halfN = M;

    // Bit-reversal table for length M
    plan->bitRev.resize(static_cast<size_t>(M));
    for (int i = 0; i < M; ++i) plan->bitRev[static_cast<size_t>(i)] = i;
    for (int i = 1, j = 0; i < M; ++i) {
        int bit = M >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        plan->bitRev[static_cast<size_t>(i)] = j;
    }

    // Determine log2(M)
    int logM = 0;
    for (int t = M; t > 1; t >>= 1) ++logM;
    plan->firstStageRadix2 = (logM & 1) != 0;

    int q = plan->firstStageRadix2 ? 2 : 1;
    for (; q * 4 <= M; q *= 4) {
        R2CFftPlan::Radix4Stage st;
        st.q = q;
        st.w1Re.resize(static_cast<size_t>(q));
        st.w1Im.resize(static_cast<size_t>(q));
        st.w2Re.resize(static_cast<size_t>(q));
        st.w2Im.resize(static_cast<size_t>(q));
        st.w3Re.resize(static_cast<size_t>(q));
        st.w3Im.resize(static_cast<size_t>(q));
        const double baseAng = -2.0 * kPi / double(q * 4);
        for (int j = 0; j < q; ++j) {
            const double a1 = baseAng * double(j);
            const double a2 = a1 * 2.0;
            const double a3 = a1 * 3.0;
            st.w1Re[static_cast<size_t>(j)] = std::cos(a1);
            st.w1Im[static_cast<size_t>(j)] = std::sin(a1);
            st.w2Re[static_cast<size_t>(j)] = std::cos(a2);
            st.w2Im[static_cast<size_t>(j)] = std::sin(a2);
            st.w3Re[static_cast<size_t>(j)] = std::cos(a3);
            st.w3Im[static_cast<size_t>(j)] = std::sin(a3);
        }
        plan->r4Stages.push_back(std::move(st));
    }

    const int halfM = M >> 1;
    plan->unpackCos.resize(static_cast<size_t>(halfM + 1));
    plan->unpackSin.resize(static_cast<size_t>(halfM + 1));
    const double uAng = -2.0 * kPi / double(realN);
    for (int k = 0; k <= halfM; ++k) {
        plan->unpackCos[static_cast<size_t>(k)] = std::cos(uAng * double(k));
        plan->unpackSin[static_cast<size_t>(k)] = std::sin(uAng * double(k));
    }

    QMutexLocker lock(&s_planMutex);
    auto &slot = s_planCache[realN];
    if (!slot) slot = plan;
    return slot;
}

#if SCOPE_SIMD_X86_GCC
__attribute__((target("avx2,fma")))
void radix4Stage_avx2(double * __restrict re, double * __restrict im,
                      int M, const R2CFftPlan::Radix4Stage &st)
{
    const int q = st.q;
    const int step = q * 4;
    const double * __restrict w1r = st.w1Re.data();
    const double * __restrict w1i = st.w1Im.data();
    const double * __restrict w2r = st.w2Re.data();
    const double * __restrict w2i = st.w2Im.data();
    const double * __restrict w3r = st.w3Re.data();
    const double * __restrict w3i = st.w3Im.data();

    for (int i = 0; i < M; i += step) {
        double * __restrict r0 = re + i;
        double * __restrict i0 = im + i;
        double * __restrict r1 = r0 + q;
        double * __restrict i1 = i0 + q;
        double * __restrict r2 = r1 + q;
        double * __restrict i2 = i1 + q;
        double * __restrict r3 = r2 + q;
        double * __restrict i3 = i2 + q;

        for (int j = 0; j < q; j += 4) {
            const __m256d a0r = _mm256_loadu_pd(r0 + j);
            const __m256d a0i = _mm256_loadu_pd(i0 + j);
            const __m256d a1r = _mm256_loadu_pd(r1 + j);
            const __m256d a1i = _mm256_loadu_pd(i1 + j);
            const __m256d a2r = _mm256_loadu_pd(r2 + j);
            const __m256d a2i = _mm256_loadu_pd(i2 + j);
            const __m256d a3r = _mm256_loadu_pd(r3 + j);
            const __m256d a3i = _mm256_loadu_pd(i3 + j);

            // t1 = w2 * a1
            const __m256d c2 = _mm256_loadu_pd(w2r + j);
            const __m256d s2 = _mm256_loadu_pd(w2i + j);
            const __m256d t1r = _mm256_fmsub_pd(a1r, c2, _mm256_mul_pd(a1i, s2));
            const __m256d t1i = _mm256_fmadd_pd(a1r, s2, _mm256_mul_pd(a1i, c2));

            // t2 = w1 * a2
            const __m256d c1 = _mm256_loadu_pd(w1r + j);
            const __m256d s1 = _mm256_loadu_pd(w1i + j);
            const __m256d t2r = _mm256_fmsub_pd(a2r, c1, _mm256_mul_pd(a2i, s1));
            const __m256d t2i = _mm256_fmadd_pd(a2r, s1, _mm256_mul_pd(a2i, c1));

            // t3 = w3 * a3
            const __m256d c3 = _mm256_loadu_pd(w3r + j);
            const __m256d s3 = _mm256_loadu_pd(w3i + j);
            const __m256d t3r = _mm256_fmsub_pd(a3r, c3, _mm256_mul_pd(a3i, s3));
            const __m256d t3i = _mm256_fmadd_pd(a3r, s3, _mm256_mul_pd(a3i, c3));

            const __m256d s0r = _mm256_add_pd(a0r, t1r);
            const __m256d s0i = _mm256_add_pd(a0i, t1i);
            const __m256d d0r = _mm256_sub_pd(a0r, t1r);
            const __m256d d0i = _mm256_sub_pd(a0i, t1i);

            const __m256d s1r = _mm256_add_pd(t2r, t3r);
            const __m256d s1i = _mm256_add_pd(t2i, t3i);
            const __m256d d1r = _mm256_sub_pd(t2r, t3r);
            const __m256d d1i = _mm256_sub_pd(t2i, t3i);

            _mm256_storeu_pd(r0 + j, _mm256_add_pd(s0r, s1r));
            _mm256_storeu_pd(i0 + j, _mm256_add_pd(s0i, s1i));
            _mm256_storeu_pd(r2 + j, _mm256_sub_pd(s0r, s1r));
            _mm256_storeu_pd(i2 + j, _mm256_sub_pd(s0i, s1i));
            _mm256_storeu_pd(r1 + j, _mm256_add_pd(d0r, d1i));
            _mm256_storeu_pd(i1 + j, _mm256_sub_pd(d0i, d1r));
            _mm256_storeu_pd(r3 + j, _mm256_sub_pd(d0r, d1i));
            _mm256_storeu_pd(i3 + j, _mm256_add_pd(d0i, d1r));
        }
    }
}
#endif

// Computes the N/2 + 1 complex bins (outRe[0..M], outIm[0..M]) of a length-N real input
// given by (src[0..copyCount-1] - mean) * win[0..copyCount-1], zero-padded to N.
void fftRealWindowedToHalfComplex(const double * __restrict src, int copyCount, int n,
                                  double mean, const double * __restrict winPtr,
                                  std::vector<double> &outRe, std::vector<double> &outIm)
{
    const auto plan = getR2CFftPlan(n);
    const int M = plan->halfN;
    outRe.resize(static_cast<size_t>(M + 1));
    outIm.resize(static_cast<size_t>(M + 1));
    double * __restrict re = outRe.data();
    double * __restrict im = outIm.data();
    const int * __restrict rev = plan->bitRev.data();

    // Fused windowing + R2C packing + bit-reversal scatter (zero extra pass!)
    const int fullPairs = copyCount >> 1;
    for (int k = 0; k < fullPairs; ++k) {
        const int idx = k << 1;
        const int dst = rev[k];
        re[dst] = (src[idx] - mean) * winPtr[idx];
        im[dst] = (src[idx + 1] - mean) * winPtr[idx + 1];
    }
    int nextPair = fullPairs;
    if ((copyCount & 1) != 0) {
        const int idx = fullPairs << 1;
        const int dst = rev[fullPairs];
        re[dst] = (src[idx] - mean) * winPtr[idx];
        im[dst] = 0.0;
        nextPair = fullPairs + 1;
    }
    for (int k = nextPair; k < M; ++k) {
        const int dst = rev[k];
        re[dst] = 0.0;
        im[dst] = 0.0;
    }

    // Optional initial Radix-2 stage (q = 1, twiddle = 1)
    if (plan->firstStageRadix2) {
        for (int i = 0; i < M; i += 2) {
            const double ar = re[i], ai = im[i];
            const double br = re[i + 1], bi = im[i + 1];
            re[i]     = ar + br;
            im[i]     = ai + bi;
            re[i + 1] = ar - br;
            im[i + 1] = ai - bi;
        }
    }

    const bool useAvx2 = ScopeSimd::hasAvx2();
    for (const auto &st : plan->r4Stages) {
        const int q = st.q;
        if (q == 1) {
            // Specialized twiddle-free Radix-4 stage (len = 4)
            for (int i = 0; i < M; i += 4) {
                const double a0r = re[i],     a0i = im[i];
                const double a1r = re[i + 1], a1i = im[i + 1];
                const double a2r = re[i + 2], a2i = im[i + 2];
                const double a3r = re[i + 3], a3i = im[i + 3];

                const double s0r = a0r + a1r, s0i = a0i + a1i;
                const double d0r = a0r - a1r, d0i = a0i - a1i;
                const double s1r = a2r + a3r, s1i = a2i + a3i;
                const double d1r = a2r - a3r, d1i = a2i - a3i;

                re[i]     = s0r + s1r; im[i]     = s0i + s1i;
                re[i + 2] = s0r - s1r; im[i + 2] = s0i - s1i;
                re[i + 1] = d0r + d1i; im[i + 1] = d0i - d1r;
                re[i + 3] = d0r - d1i; im[i + 3] = d0i + d1r;
            }
            continue;
        }
#if SCOPE_SIMD_X86_GCC
        if (useAvx2 && q >= 4) {
            radix4Stage_avx2(re, im, M, st);
            continue;
        }
#endif
        const int step = q * 4;
        const double * __restrict w1r = st.w1Re.data();
        const double * __restrict w1i = st.w1Im.data();
        const double * __restrict w2r = st.w2Re.data();
        const double * __restrict w2i = st.w2Im.data();
        const double * __restrict w3r = st.w3Re.data();
        const double * __restrict w3i = st.w3Im.data();
        for (int i = 0; i < M; i += step) {
            double * __restrict r0 = re + i;
            double * __restrict i0 = im + i;
            double * __restrict r1 = r0 + q;
            double * __restrict i1 = i0 + q;
            double * __restrict r2 = r1 + q;
            double * __restrict i2 = i1 + q;
            double * __restrict r3 = r2 + q;
            double * __restrict i3 = i2 + q;
            for (int j = 0; j < q; ++j) {
                const double a0r = r0[j], a0i = i0[j];
                const double a1r = r1[j], a1i = i1[j];
                const double a2r = r2[j], a2i = i2[j];
                const double a3r = r3[j], a3i = i3[j];

                const double t1r = a1r * w2r[j] - a1i * w2i[j];
                const double t1i = a1r * w2i[j] + a1i * w2r[j];
                const double t2r = a2r * w1r[j] - a2i * w1i[j];
                const double t2i = a2r * w1i[j] + a2i * w1r[j];
                const double t3r = a3r * w3r[j] - a3i * w3i[j];
                const double t3i = a3r * w3i[j] + a3i * w3r[j];

                const double s0r = a0r + t1r, s0i = a0i + t1i;
                const double d0r = a0r - t1r, d0i = a0i - t1i;
                const double s1r = t2r + t3r, s1i = t2i + t3i;
                const double d1r = t2r - t3r, d1i = t2i - t3i;

                r0[j] = s0r + s1r; i0[j] = s0i + s1i;
                r2[j] = s0r - s1r; i2[j] = s0i - s1i;
                r1[j] = d0r + d1i; i1[j] = d0i - d1r;
                r3[j] = d0r - d1i; i3[j] = d0i + d1r;
            }
        }
    }

    // In-place R2C unpack from M-point complex DFT to (M+1)-point real half-spectrum
    const double z0r = re[0];
    const double z0i = im[0];
    re[0] = z0r + z0i;
    im[0] = 0.0;
    re[M] = z0r - z0i;
    im[M] = 0.0;

    const int halfM = M >> 1;
    const double * __restrict uCos = plan->unpackCos.data();
    const double * __restrict uSin = plan->unpackSin.data();
    for (int k = 1; k < halfM; ++k) {
        const int mk = M - k;
        const double zkr = re[k], zki = im[k];
        const double zmr = re[mk], zmi = im[mk];

        const double ar = 0.5 * (zkr + zmr);
        const double ai = 0.5 * (zki - zmi);
        const double br = 0.5 * (zki + zmi);
        const double bi = 0.5 * (zmr - zkr);

        const double ck = uCos[k];
        const double sk = uSin[k];
        const double tr = ck * br - sk * bi;
        const double ti = ck * bi + sk * br;

        re[k]  = ar + tr;
        im[k]  = ai + ti;
        re[mk] = ar - tr;
        im[mk] = ti - ai;
    }
    // k == halfM
    im[halfM] = -im[halfM];
}

void estimateLevelsHistogram(const double *samples, int n, double minV, double maxV,
                             double *vBase, double *vTop)
{
    *vBase = minV;
    *vTop = maxV;
    const double span = maxV - minV;
    if (n < 24 || span <= 1e-12) return;

    constexpr int kBins = 100;
    std::array<int, kBins> hist{};
    const double invSpan = double(kBins - 1) / span;
    ScopeSimd::histogram100F64(samples, n, minV, invSpan, hist.data());
    int lowBin = 0, lowCount = -1;
    int highBin = kBins - 1, highCount = -1;
    for (int b = 0; b < kBins / 2; ++b) {
        if (hist[static_cast<size_t>(b)] > lowCount) { lowCount = hist[static_cast<size_t>(b)]; lowBin = b; }
    }
    for (int b = kBins / 2; b < kBins; ++b) {
        if (hist[static_cast<size_t>(b)] >= highCount) { highCount = hist[static_cast<size_t>(b)]; highBin = b; }
    }
    const double lowV = minV + (lowBin + 0.5) * span / kBins;
    const double highV = minV + (highBin + 0.5) * span / kBins;
    if (lowCount + highCount >= n * 0.12 && (highV - lowV) >= span * 0.25) {
        *vBase = lowV;
        *vTop = highV;
    }
}

void estimateLevelsHistogramI16(const qint16 *raw, int n, qint16 mn, qint16 mx,
                                double scale, double offset,
                                double *vBase, double *vTop)
{
    const double vA = double(mn) * scale + offset;
    const double vB = double(mx) * scale + offset;
    const double minV = qMin(vA, vB);
    const double maxV = qMax(vA, vB);
    *vBase = minV;
    *vTop = maxV;
    const int spanCode = int(mx) - int(mn);
    if (n < 24 || spanCode <= 0 || std::abs(scale) <= 1e-18) return;

    constexpr int kBins = 100;
    std::array<int, kBins> hist{};
    const int mnI = int(mn);
    const double invSpan = double(kBins - 1) / double(spanCode);
    const bool flip = (scale < 0.0);
    // Use fixed-point Q16 multiplier so inner loop is pure integer!
    const quint32 scaleQ16 = static_cast<quint32>(invSpan * 65536.0 + 0.5);
    for (int i = 0; i < n; ++i) {
        int b = static_cast<int>((quint32(int(raw[i]) - mnI) * scaleQ16) >> 16);
        if (b >= kBins) b = kBins - 1;
        if (flip) b = (kBins - 1) - b;
        ++hist[static_cast<size_t>(b)];
    }
    int lowBin = 0, lowCount = -1;
    int highBin = kBins - 1, highCount = -1;
    for (int b = 0; b < kBins / 2; ++b) {
        if (hist[static_cast<size_t>(b)] > lowCount) { lowCount = hist[static_cast<size_t>(b)]; lowBin = b; }
    }
    for (int b = kBins / 2; b < kBins; ++b) {
        if (hist[static_cast<size_t>(b)] >= highCount) { highCount = hist[static_cast<size_t>(b)]; highBin = b; }
    }
    const double span = maxV - minV;
    const double lowV = minV + (lowBin + 0.5) * span / kBins;
    const double highV = minV + (highBin + 0.5) * span / kBins;
    if (lowCount + highCount >= n * 0.12 && (highV - lowV) >= span * 0.25) {
        *vBase = lowV;
        *vTop = highV;
    }
}

struct EdgeSummary {
    double medianFreqHz = 0.0;
    double posWidthSec = 0.0;
    double negWidthSec = 0.0;
    double riseTimeSec = 0.0;
    double fallTimeSec = 0.0;
};

EdgeSummary analyzeEdgesFast(const double *samples, int n, double sampleRate,
                             double vBase, double vTop,
                             bool needRiseFall, bool needWidths,
                             std::vector<double> *outRising50 = nullptr)
{
    EdgeSummary res;
    if (n < 4 || sampleRate <= 0.0) return res;
    const double amp = vTop - vBase;
    if (amp <= 1e-9) return res;

    const double th10 = vBase + 0.1 * amp;
    const double th50 = vBase + 0.5 * amp;
    const double th90 = vBase + 0.9 * amp;
    const double hyst = qMax(1e-9, amp * 0.08);
    const double loTh = th50 - hyst;
    const double hiTh = th50 + hyst;

    bool highState = samples[0] >= th50;
    double last10Up = -1.0;
    double last90Down = -1.0;

    std::vector<double> risingLocal;
    std::vector<double> &rising50 = outRising50 ? *outRising50 : risingLocal;
    rising50.clear();
    rising50.reserve(static_cast<size_t>(qMin(n / 8, 8192)));

    double riseSum = 0.0, fallSum = 0.0;
    int riseCnt = 0, fallCnt = 0;

    // Online pulse-width accumulators (identical semantics to matched rising->falling & falling->rising)
    bool hasPendingRise = false, hasPendingFall = false;
    double pendingRiseT = 0.0, pendingFallT = 0.0;
    double posSum = 0.0, negSum = 0.0;
    int posCnt = 0, negCnt = 0;

    if (!needRiseFall) {
        // Ultra-fast AVX2 alternating threshold jump scan (8 doubles/iter, zero per-sample branches)
        int i = 1;
        int lastEdgeIdx = 0;
        while (i < n) {
            if (!highState) {
                i = ScopeSimd::findFirstGeF64(samples, i, n, hiTh);
                if (i >= n) break;
                highState = true;
                double t50 = interpCrossing(samples[i - 1], samples[i], th50, i - 1);
                for (int k = i; k > lastEdgeIdx; --k) {
                    if (samples[k - 1] <= th50 && samples[k] >= th50) {
                        t50 = interpCrossing(samples[k - 1], samples[k], th50, k - 1);
                        break;
                    }
                }
                lastEdgeIdx = i;
                rising50.push_back(t50);
                if (needWidths) {
                    if (hasPendingFall && t50 > pendingFallT) {
                        negSum += (t50 - pendingFallT);
                        ++negCnt;
                        hasPendingFall = false;
                    }
                    pendingRiseT = t50;
                    hasPendingRise = true;
                }
                ++i;
            } else {
                i = ScopeSimd::findFirstLeF64(samples, i, n, loTh);
                if (i >= n) break;
                highState = false;
                if (needWidths) {
                    double t50 = interpCrossing(samples[i - 1], samples[i], th50, i - 1);
                    for (int k = i; k > lastEdgeIdx; --k) {
                        if (samples[k - 1] >= th50 && samples[k] <= th50) {
                            t50 = interpCrossing(samples[k - 1], samples[k], th50, k - 1);
                            break;
                        }
                    }
                    if (hasPendingRise && t50 > pendingRiseT) {
                        posSum += (t50 - pendingRiseT);
                        ++posCnt;
                        hasPendingRise = false;
                    }
                    pendingFallT = t50;
                    hasPendingFall = true;
                }
                lastEdgeIdx = i;
                ++i;
            }
        }
    } else {
        const bool useAvx2 = ScopeSimd::hasAvx2();
        double p = samples[0];
        int lastEdgeIdx = 0;
        for (int i = 1; i < n; ++i) {
#if SCOPE_SIMD_X86_GCC
            if (useAvx2) {
                if (!highState) {
                    if (p < th10) {
                        i = ScopeSimd::findFirstGeF64_avx2(samples, i, n, th10);
                        if (i >= n) break;
                        p = samples[i - 1];
                    } else if (p > th10 && p < hiTh) {
                        i = ScopeSimd::findFirstOutsideOpenRangeF64_avx2(samples, i, n, th10, hiTh);
                        if (i >= n) break;
                        p = samples[i - 1];
                    }
                } else {
                    if (p > th90) {
                        i = ScopeSimd::findFirstLeF64_avx2(samples, i, n, th90);
                        if (i >= n) break;
                        p = samples[i - 1];
                    } else if (p > loTh && p < th90) {
                        i = ScopeSimd::findFirstOutsideOpenRangeF64_avx2(samples, i, n, loTh, th90);
                        if (i >= n) break;
                        p = samples[i - 1];
                    }
                }
            }
#endif
            const double c = samples[i];

            if (p < th10 && c >= th10) last10Up = interpCrossing(p, c, th10, i - 1);
            if (p > th90 && c <= th90) last90Down = interpCrossing(p, c, th90, i - 1);

            if (!highState) {
                if (p < hiTh && c >= hiTh) {
                    highState = true;
                    double t50 = interpCrossing(p, c, th50, i - 1);
                    for (int k = i; k > lastEdgeIdx; --k) {
                        if (samples[k - 1] <= th50 && samples[k] >= th50) {
                            t50 = interpCrossing(samples[k - 1], samples[k], th50, k - 1);
                            break;
                        }
                    }
                    lastEdgeIdx = i;
                    rising50.push_back(t50);
                    if (needWidths) {
                        if (hasPendingFall && t50 > pendingFallT) {
                            negSum += (t50 - pendingFallT);
                            ++negCnt;
                            hasPendingFall = false;
                        }
                        pendingRiseT = t50;
                        hasPendingRise = true;
                    }
                }
            } else {
                if (p > loTh && c <= loTh) {
                    highState = false;
                    if (needWidths) {
                        double t50 = interpCrossing(p, c, th50, i - 1);
                        for (int k = i; k > lastEdgeIdx; --k) {
                            if (samples[k - 1] >= th50 && samples[k] <= th50) {
                                t50 = interpCrossing(samples[k - 1], samples[k], th50, k - 1);
                                break;
                            }
                        }
                        if (hasPendingRise && t50 > pendingRiseT) {
                            posSum += (t50 - pendingRiseT);
                            ++posCnt;
                            hasPendingRise = false;
                        }
                        pendingFallT = t50;
                        hasPendingFall = true;
                    }
                    lastEdgeIdx = i;
                }
            }

            if (last10Up >= 0.0 && p < th90 && c >= th90) {
                const double t90 = interpCrossing(p, c, th90, i - 1);
                if (t90 > last10Up) { riseSum += (t90 - last10Up); ++riseCnt; }
                last10Up = -1.0;
            }
            if (last90Down >= 0.0 && p > th10 && c <= th10) {
                const double t10 = interpCrossing(p, c, th10, i - 1);
                if (t10 > last90Down) { fallSum += (t10 - last90Down); ++fallCnt; }
                last90Down = -1.0;
            }
            p = c;
        }
    }

    if (rising50.size() >= 2) {
        const size_t m = rising50.size() - 1;
        std::vector<double> diffs(m);
        for (size_t i = 0; i < m; ++i)
            diffs[i] = rising50[i + 1] - rising50[i];
        const size_t mid = m / 2;
        std::nth_element(diffs.begin(), diffs.begin() + ptrdiff_t(mid), diffs.end());
        double med = diffs[mid];
        if ((m & 1u) == 0u) {
            const double loMax = *std::max_element(diffs.begin(), diffs.begin() + ptrdiff_t(mid));
            med = 0.5 * (loMax + med);
        }
        if (med > 0.0) {
            const double loLim = med * 0.8;
            const double hiLim = med * 1.2;
            double sumP = 0.0;
            int cntP = 0;
            for (double d : diffs) {
                if (d >= loLim && d <= hiLim) {
                    sumP += d;
                    ++cntP;
                }
            }
            if (cntP > 0) res.medianFreqHz = sampleRate * double(cntP) / sumP;
        }
    }
    if (posCnt > 0) res.posWidthSec = (posSum / double(posCnt)) / sampleRate;
    if (negCnt > 0) res.negWidthSec = (negSum / double(negCnt)) / sampleRate;
    if (riseCnt > 0) res.riseTimeSec = (riseSum / double(riseCnt)) / sampleRate;
    if (fallCnt > 0) res.fallTimeSec = (fallSum / double(fallCnt)) / sampleRate;
    return res;
}

template <typename SampleFn>
double fitTransitionCrossing(const SampleFn &sampleAt,
                             int startIdx, int endIdx, double level, bool falling)
{
    if (endIdx <= startIdx) return double(startIdx);
    if (endIdx - startIdx == 1) {
        return interpCrossing(sampleAt(startIdx), sampleAt(endIdx), level, startIdx);
    }
    const int n = endIdx - startIdx + 1;
    double sumX = 0.0, sumY = 0.0;
    for (int k = startIdx; k <= endIdx; ++k) {
        sumX += double(k);
        sumY += sampleAt(k);
    }
    const double meanX = sumX / double(n);
    const double meanY = sumY / double(n);
    double sxx = 0.0, sxy = 0.0;
    for (int k = startIdx; k <= endIdx; ++k) {
        const double dx = double(k) - meanX;
        const double dy = sampleAt(k) - meanY;
        sxx += dx * dx;
        sxy += dx * dy;
    }
    const double slope = (sxx > 1e-12) ? (sxy / sxx) : 0.0;
    const bool validSlope = falling ? (slope < -1e-12) : (slope > 1e-12);
    if (validSlope) {
        const double crossing = meanX + (level - meanY) / slope;
        return qBound(double(startIdx), crossing, double(endIdx));
    }
    for (int k = startIdx + 1; k <= endIdx; ++k) {
        const double v0 = sampleAt(k - 1);
        const double v1 = sampleAt(k);
        const bool match = falling ? (v0 >= level && v1 <= level && v1 < v0)
                                   : (v0 <= level && v1 >= level && v1 > v0);
        if (match) return interpCrossing(v0, v1, level, k - 1);
    }
    return 0.5 * double(startIdx + endIdx);
}

template <typename SampleFn>
bool findConfirmedCrossings(const SampleFn &sampleAt,
                            int preLo, int lo, int hi,
                            double level, double hyst, bool falling,
                            QVector<double> &outCrossings,
                            QVector<int> *outConfirmIndices = nullptr)
{
    outCrossings.clear();
    if (outConfirmIndices) outConfirmIndices->clear();
    bool armed = false;
    int lastArmIdx = preLo;
    for (int i = preLo; i < lo; ++i) {
        const double v = sampleAt(i);
        if (!falling) {
            if (v <= level - hyst) { armed = true; lastArmIdx = i; }
            else if (v >= level + hyst) { armed = false; }
        } else {
            if (v >= level + hyst) { armed = true; lastArmIdx = i; }
            else if (v <= level - hyst) { armed = false; }
        }
    }
    for (int i = lo; i <= hi; ++i) {
        const double v = sampleAt(i);
        if (!falling) {
            if (v <= level - hyst) {
                armed = true;
                lastArmIdx = i;
            } else if (armed && v >= level + hyst) {
                outCrossings.append(fitTransitionCrossing(sampleAt, lastArmIdx, i, level, false));
                if (outConfirmIndices) outConfirmIndices->append(i);
                armed = false;
            }
        } else {
            if (v >= level + hyst) {
                armed = true;
                lastArmIdx = i;
            } else if (armed && v <= level - hyst) {
                outCrossings.append(fitTransitionCrossing(sampleAt, lastArmIdx, i, level, true));
                if (outConfirmIndices) outConfirmIndices->append(i);
                armed = false;
            }
        }
    }
    return !outCrossings.isEmpty();
}

// Polyphase Sinc FIR kernel cache (eliminates 44K-89K sin()/cos() per paint!)
struct SincPolyphaseTable {
    int steps = 0;
    int rad = 0;
    int taps = 0; // 2 * rad
    std::vector<double> rawWeights;  // (steps - 1) * taps
    std::vector<double> normWeights; // (steps - 1) * taps (pre-normalized for interior samples)
};

std::shared_ptr<const SincPolyphaseTable> getSincTable(int steps, int rad)
{
    const int key = (steps << 8) | rad;
    static QMutex s_sincMutex;
    static std::unordered_map<int, std::shared_ptr<const SincPolyphaseTable>> s_sincCache;
    {
        QMutexLocker lock(&s_sincMutex);
        auto it = s_sincCache.find(key);
        if (it != s_sincCache.end()) return it->second;
    }

    auto tbl = std::make_shared<SincPolyphaseTable>();
    tbl->steps = steps;
    tbl->rad = rad;
    const int taps = 2 * rad;
    tbl->taps = taps;
    tbl->rawWeights.resize(static_cast<size_t>((steps - 1) * taps));
    tbl->normWeights.resize(static_cast<size_t>((steps - 1) * taps));

    for (int s = 1; s < steps; ++s) {
        const double frac = double(s) / double(steps);
        double *rw = tbl->rawWeights.data() + size_t((s - 1) * taps);
        double *nw = tbl->normWeights.data() + size_t((s - 1) * taps);
        double wSum = 0.0;
        for (int tIdx = 0; tIdx < taps; ++tIdx) {
            const int d = tIdx - (rad - 1); // k - idx in [-(rad-1) .. +rad]
            const double x = frac - double(d);
            const double ax = std::abs(x);
            double w = 0.0;
            if (ax < double(rad)) {
                const double win = 0.5 * (1.0 + std::cos(kPi * x / double(rad)));
                const double sinc = (ax < 1e-9) ? 1.0 : std::sin(kPi * x) / (kPi * x);
                w = sinc * win;
            }
            rw[tIdx] = w;
            wSum += w;
        }
        const double inv = (std::abs(wSum) > 1e-12) ? (1.0 / wSum) : 0.0;
        for (int tIdx = 0; tIdx < taps; ++tIdx)
            nw[tIdx] = rw[tIdx] * inv;
    }

    QMutexLocker lock(&s_sincMutex);
    auto &slot = s_sincCache[key];
    if (!slot) slot = tbl;
    return slot;
}

} // namespace

double ScopeMeasureResult::metricValue(MeasureMetric metric, bool *hasValue) const
{
    auto setOk = [&](bool ok, double v) {
        if (hasValue) *hasValue = ok;
        return ok ? v : 0.0;
    };
    if (!valid) return setOk(false, 0.0);
    switch (metric) {
    case MeasureMetric::Vpp:       return setOk(true, vpp);
    case MeasureMetric::Rms:       return setOk(true, rmsV);
    case MeasureMetric::Mean:      return setOk(true, meanV);
    case MeasureMetric::Min:       return setOk(true, minV);
    case MeasureMetric::Max:       return setOk(true, maxV);
    case MeasureMetric::Freq:      return setOk(freqHz > 0.0, freqHz);
    case MeasureMetric::Period:    return setOk(periodSec > 0.0, periodSec);
    case MeasureMetric::AcRms:     return setOk(true, acRmsV);
    case MeasureMetric::PosWidth:  return setOk(posWidthSec > 0.0, posWidthSec);
    case MeasureMetric::NegWidth:  return setOk(negWidthSec > 0.0, negWidthSec);
    case MeasureMetric::Duty:      return setOk(dutyPct > 0.0, dutyPct);
    case MeasureMetric::RiseTime:  return setOk(riseTimeSec > 0.0, riseTimeSec);
    case MeasureMetric::FallTime:  return setOk(fallTimeSec > 0.0, fallTimeSec);
    case MeasureMetric::Overshoot: return setOk(vpp > 1e-9, overshootPct);
    case MeasureMetric::Count:     break;
    }
    return setOk(false, 0.0);
}

void MetricStats::push(double value)
{
    if (count == 0) {
        minimum = value;
        maximum = value;
        mean = value;
        m2 = 0.0;
    } else {
        minimum = qMin(minimum, value);
        maximum = qMax(maximum, value);
        const double delta = value - mean;
        mean += delta / double(count + 1);
        m2 += delta * (value - mean);
    }
    current = value;
    ++count;
}

void MetricStats::clear()
{
    count = 0;
    current = 0.0;
    mean = 0.0;
    m2 = 0.0;
    minimum = 0.0;
    maximum = 0.0;
}

double MetricStats::stdDev() const
{
    return (count > 1 && m2 > 0.0) ? std::sqrt(m2 / double(count - 1)) : 0.0;
}

void MeasurementStatsAccumulator::reset()
{
    for (auto &chStats : m_data)
        for (auto &m : chStats) m.clear();
}

void MeasurementStatsAccumulator::resetChannel(int ch)
{
    if (ch < 0 || ch >= kChannels) return;
    for (auto &m : m_data[ch]) m.clear();
}

void MeasurementStatsAccumulator::record(int ch, const ScopeMeasureResult &result)
{
    if (ch < 0 || ch >= kChannels || !result.valid) return;
    for (int i = 0; i < kMetrics; ++i) {
        bool ok = false;
        const double v = result.metricValue(static_cast<MeasureMetric>(i), &ok);
        if (ok) m_data[ch][i].push(v);
    }
}

MetricStats MeasurementStatsAccumulator::stats(int ch, MeasureMetric metric) const
{
    const int idx = static_cast<int>(metric);
    if (ch < 0 || ch >= kChannels || idx < 0 || idx >= kMetrics) return {};
    return m_data[ch][idx];
}

namespace ScopeDsp {

double effectiveScale(const ChannelConditionParams &params)
{
    return VoltageConverter::makeK(params.rangeVpp, params.probe, params.cardRange)
         * (params.inverted ? -1.0 : 1.0);
}

void applyLowPassInPlace(QVector<double> &values, double cutoffHz, double sampleRate)
{
    const int n = values.size();
    if (n < 3 || cutoffHz <= 0.0 || sampleRate <= 0.0 || cutoffHz >= sampleRate * 0.48)
        return;

    const double k = std::tan(kPi * cutoffHz / sampleRate);
    const double norm = 1.0 / (1.0 + std::sqrt(2.0) * k + k * k);
    const double b0 = k * k * norm;
    const double b1 = 2.0 * b0;
    const double b2 = b0;
    const double a1 = 2.0 * (k * k - 1.0) * norm;
    const double a2 = (1.0 - std::sqrt(2.0) * k + k * k) * norm;

    double * __restrict vPtr = values.data();
    const double base = vPtr[0];
    double x1 = 0.0, x2 = 0.0;
    double y1 = 0.0, y2 = 0.0;
    for (int i = 0; i < n; ++i) {
        const double x0 = vPtr[i] - base;
        const double y0 = b0 * x0 + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1;
        x1 = x0;
        y2 = y1;
        y1 = y0;
        vPtr[i] = base + y0;
    }
}

void conditionSamplesInPlace(const qint16 *raw, int count,
                             const ChannelConditionParams &params,
                             QVector<double> &out)
{
    if (!raw || count <= 0) {
        out.clear();
        return;
    }
    out.resize(count);
    double * __restrict dst = out.data();
    if (params.coupling == CouplingMode::GND) {
        std::fill(dst, dst + count, 0.0);
        return;
    }
    const double scale = effectiveScale(params);
    if (params.coupling == CouplingMode::AC && !params.hardwareAcApplied) {
        qint16 mn = 0, mx = 0;
        qint64 sum = 0;
        ScopeSimd::minMaxSumI16(raw, count, mn, mx, sum);
        const double meanCode = double(sum) / double(count);
        ScopeSimd::convertI16ToDouble(raw, dst, count, scale, -meanCode * scale);
    } else {
        ScopeSimd::convertI16ToDouble(raw, dst, count, scale, params.offsetV);
    }
    if (params.bwLimitHz > 0 && params.sampleRate > 0.0)
        applyLowPassInPlace(out, double(params.bwLimitHz), params.sampleRate);
}

QVector<double> conditionSamples(const qint16 *raw, int count, const ChannelConditionParams &params)
{
    QVector<double> out;
    conditionSamplesInPlace(raw, count, params, out);
    return out;
}

QVector<double> applyHiRes(const QVector<double> &values, int boxWidth)
{
    const int n = values.size();
    if (n <= 1 || boxWidth <= 1) return values;
    const int w = qBound(2, boxWidth, qMin(32, n));
    const int left = w / 2;
    const double * __restrict src = values.constData();
    QVector<double> out(n);
    double * __restrict dst = out.data();
    const double invW = 1.0 / double(w);

    // O(1) memory sliding window (no prefix[n+1] heap allocation, no per-sample division)
    double winSum = 0.0;
    for (int k = 0; k < w; ++k) winSum += src[k];
    const double firstAvg = winSum * invW;

    // Leading edge: [0 .. left] all map to window [0, w)
    const int leadEnd = qMin(n, left + 1);
    for (int i = 0; i < leadEnd; ++i)
        dst[i] = firstAvg;

    // Interior: window [i - left, i - left + w), strictly width w
    const int bodyEnd = n - (w - left) + 1;
    int a = 0;
    int b = w;
    for (int i = leadEnd; i < bodyEnd; ++i) {
        winSum += src[b] - src[a];
        ++a;
        ++b;
        // Periodically refresh sum every 4096 steps to avoid floating-point drift
        if ((i & 4095) == 0) {
            double exact = 0.0;
            for (int k = a; k < b; ++k) exact += src[k];
            winSum = exact;
        }
        dst[i] = winSum * invW;
    }

    // Trailing edge: [bodyEnd .. n-1] all map to last window [n - w, n)
    if (bodyEnd < n) {
        double lastSum = 0.0;
        for (int k = n - w; k < n; ++k) lastSum += src[k];
        const double lastAvg = lastSum * invW;
        for (int i = qMax(leadEnd, bodyEnd); i < n; ++i)
            dst[i] = lastAvg;
    }
    return out;
}

QVector<QPointF> interpolateSinc(const QVector<double> &values, int firstIndex, int lastIndex,
                                 int subSteps, int radius)
{
    QVector<QPointF> pts;
    const int n = values.size();
    if (n <= 0 || firstIndex > lastIndex) return pts;
    const int lo = qBound(0, firstIndex, n - 1);
    const int hi = qBound(lo, lastIndex, n - 1);
    const int steps = qBound(2, subSteps, 16);
    const int rad = qBound(4, radius, 12);

    const auto tbl = getSincTable(steps, rad);
    const int taps = tbl->taps;
    const double invSteps = 1.0 / double(steps);
    const double * __restrict vPtr = values.constData();

    const int outCount = (hi - lo) * steps + 1;
    pts.resize(outCount);
    QPointF * __restrict outPtr = pts.data();
    int outPos = 0;

    for (int idx = lo; idx < hi; ++idx) {
        outPtr[outPos++] = QPointF(double(idx), vPtr[idx]);
        const bool interior = (idx >= rad - 1) && (idx + rad < n);
        if (interior) {
            const double * __restrict base = vPtr + (idx - rad + 1);
            for (int s = 1; s < steps; ++s) {
                const double * __restrict w = tbl->normWeights.data() + size_t((s - 1) * taps);
                double sum = 0.0;
                for (int tIdx = 0; tIdx < taps; ++tIdx)
                    sum += base[tIdx] * w[tIdx];
                outPtr[outPos++] = QPointF(double(idx) + double(s) * invSteps, sum);
            }
        } else {
            const int kLo = qMax(0, idx - rad + 1);
            const int kHi = qMin(n - 1, idx + rad);
            const int tOffset = kLo - (idx - rad + 1);
            const int kCnt = kHi - kLo + 1;
            const double * __restrict base = vPtr + kLo;
            for (int s = 1; s < steps; ++s) {
                const double * __restrict rw = tbl->rawWeights.data() + size_t((s - 1) * taps + tOffset);
                double sum = 0.0;
                double wSum = 0.0;
                for (int k = 0; k < kCnt; ++k) {
                    const double wk = rw[k];
                    sum += base[k] * wk;
                    wSum += wk;
                }
                const double y = (std::abs(wSum) > 1e-12) ? (sum / wSum) : vPtr[idx];
                outPtr[outPos++] = QPointF(double(idx) + double(s) * invSteps, y);
            }
        }
    }
    outPtr[outPos++] = QPointF(double(hi), vPtr[hi]);
    return pts;
}

QVector<double> computeMath(const MathConfig &cfg,
                            const QVector<double> &a,
                            const QVector<double> &b,
                            double sampleRate,
                            const QString &unitA,
                            const QString &unitB,
                            QString *outUnit)
{
    const bool singleSource = (cfg.op == MathOp::Diff || cfg.op == MathOp::Integ || cfg.op == MathOp::LowPass);
    const int n = singleSource ? a.size() : qMin(a.size(), b.size());
    QVector<double> out;
    if (n <= 0) return out;
    out.resize(n);

    if (outUnit) {
        switch (cfg.op) {
        case MathOp::Sub:
        case MathOp::Add:
        case MathOp::LowPass:
            *outUnit = unitA;
            break;
        case MathOp::Mul:
            if ((unitA == QStringLiteral("V") && unitB == QStringLiteral("A")) ||
                (unitA == QStringLiteral("A") && unitB == QStringLiteral("V"))) {
                *outUnit = QStringLiteral("W");
            } else if (unitA == unitB) {
                *outUnit = QStringLiteral("%1²").arg(unitA);
            } else {
                *outUnit = QStringLiteral("%1·%2").arg(unitA, unitB);
            }
            break;
        case MathOp::Diff:
            *outUnit = QStringLiteral("%1/ms").arg(unitA);
            break;
        case MathOp::Integ:
            *outUnit = QStringLiteral("%1·ms").arg(unitA);
            break;
        }
    }

    double * __restrict dst = out.data();
    const double * __restrict aPtr = a.constData();
    const double * __restrict bPtr = singleSource ? nullptr : b.constData();

    switch (cfg.op) {
    case MathOp::Sub:
        for (int i = 0; i < n; ++i) dst[i] = aPtr[i] - bPtr[i];
        break;
    case MathOp::Add:
        for (int i = 0; i < n; ++i) dst[i] = aPtr[i] + bPtr[i];
        break;
    case MathOp::Mul:
        for (int i = 0; i < n; ++i) dst[i] = aPtr[i] * bPtr[i];
        break;
    case MathOp::Diff: {
        const double invDtMs = sampleRate > 0.0 ? (sampleRate / 1000.0) : 1.0;
        const double halfInvDtMs = 0.5 * invDtMs;
        dst[0] = (n > 1) ? (aPtr[1] - aPtr[0]) * invDtMs : 0.0;
        for (int i = 1; i + 1 < n; ++i)
            dst[i] = (aPtr[i + 1] - aPtr[i - 1]) * halfInvDtMs;
        if (n > 1) dst[n - 1] = (aPtr[n - 1] - aPtr[n - 2]) * invDtMs;
        break;
    }
    case MathOp::Integ: {
        const double dtMs = sampleRate > 0.0 ? (1000.0 / sampleRate) : 1.0;
        const double halfDtMs = 0.5 * dtMs;
        double mean = 0.0;
        for (int i = 0; i < n; ++i) mean += aPtr[i];
        mean /= double(n);
        double acc = 0.0;
        dst[0] = 0.0;
        double prev = aPtr[0] - mean;
        for (int i = 1; i < n; ++i) {
            const double cur = aPtr[i] - mean;
            acc += (prev + cur) * halfDtMs;
            dst[i] = acc;
            prev = cur;
        }
        break;
    }
    case MathOp::LowPass:
        out = a;
        applyLowPassInPlace(out, cfg.lowPassHz, sampleRate);
        break;
    }
    return out;
}

FftResult computeFft(const QVector<double> &samples, double sampleRate,
                     FftWindow window, bool unitDbv, int samplePoints)
{
    FftResult res;
    if (samples.size() < 64 || !(sampleRate > 0.0) ||
        !FftConfig::supportsSamplePoints(samplePoints) || samples.size() < samplePoints)
        return res;

    int n = 64;
    if (samplePoints > 0) {
        n = samplePoints;
    } else if (samples.size() >= 256) {
        n = 256;
        while ((n << 1) <= samples.size() && (n << 1) <= FftConfig::AutoSampleLimit) n <<= 1;
    } else {
        while (n < samples.size()) n <<= 1;
    }

    const int copyCount = qMin(n, samples.size());
    const int offset = samples.size() - copyCount;
    const double * __restrict src = samples.constData() + offset;

    double mnDummy = 0.0, mxDummy = 0.0, sum = 0.0, sqDummy = 0.0;
    ScopeSimd::minMaxSumSumSqF64(src, copyCount, mnDummy, mxDummy, sum, sqDummy);
    const double mean = sum / double(copyCount);

    const auto cw = getCachedWindow(window, copyCount);
    const double winSum = cw->winSum;
    if (winSum <= 1e-12) return res;

    thread_local std::vector<double> tlRe;
    thread_local std::vector<double> tlIm;
    fftRealWindowedToHalfComplex(src, copyCount, n, mean, cw->weights.data(), tlRe, tlIm);

    const int bins = n / 2 + 1;
    res.frequenciesHz.resize(bins);
    res.magnitudes.resize(bins);
    double * __restrict freqPtr = res.frequenciesHz.data();
    double * __restrict magPtr = res.magnitudes.data();
    const double * __restrict rePtr = tlRe.data();
    const double * __restrict imPtr = tlIm.data();

    const double df = sampleRate / double(n);
    const double scalePeakToRms = 1.0 / std::sqrt(2.0);
    const double edgeGain = scalePeakToRms / winSum;
    const double midGain = 2.0 * edgeGain;

    double minVal = unitDbv ? -140.0 : 0.0;
    double maxVal = unitDbv ? -140.0 : 0.0;

    if (unitDbv) {
        // Avoid std::hypot & std::sqrt completely: 20*log10(sqrt(p)*g) == 10*log10(p) + 20*log10(g)
        const double edgeDbOff = 20.0 * std::log10(edgeGain);
        const double midDbOff = 20.0 * std::log10(midGain);
        const double edgePFloor = (1e-7 / edgeGain) * (1e-7 / edgeGain);
        const double midPFloor = (1e-7 / midGain) * (1e-7 / midGain);

        // k = 0
        {
            freqPtr[0] = 0.0;
            const double p = rePtr[0] * rePtr[0] + imPtr[0] * imPtr[0];
            const double val = (p > edgePFloor) ? (10.0 * std::log10(p) + edgeDbOff) : -140.0;
            magPtr[0] = val;
            maxVal = val;
        }
        // k = 1 .. bins - 2
        for (int k = 1; k < bins - 1; ++k) {
            freqPtr[k] = double(k) * df;
            const double p = rePtr[k] * rePtr[k] + imPtr[k] * imPtr[k];
            const double val = (p > midPFloor) ? (10.0 * std::log10(p) + midDbOff) : -140.0;
            magPtr[k] = val;
            if (val < minVal) minVal = val;
            if (val > maxVal) maxVal = val;
        }
        // k = bins - 1 (Nyquist)
        {
            const int k = bins - 1;
            freqPtr[k] = double(k) * df;
            const double p = rePtr[k] * rePtr[k] + imPtr[k] * imPtr[k];
            const double val = (p > edgePFloor) ? (10.0 * std::log10(p) + edgeDbOff) : -140.0;
            magPtr[k] = val;
            if (val < minVal) minVal = val;
            if (val > maxVal) maxVal = val;
        }
    } else {
        // k = 0
        {
            freqPtr[0] = 0.0;
            const double val = std::sqrt(rePtr[0] * rePtr[0] + imPtr[0] * imPtr[0]) * edgeGain;
            magPtr[0] = val;
            maxVal = val;
        }
        for (int k = 1; k < bins - 1; ++k) {
            freqPtr[k] = double(k) * df;
            const double val = std::sqrt(rePtr[k] * rePtr[k] + imPtr[k] * imPtr[k]) * midGain;
            magPtr[k] = val;
            if (val < minVal) minVal = val;
            if (val > maxVal) maxVal = val;
        }
        {
            const int k = bins - 1;
            freqPtr[k] = double(k) * df;
            const double val = std::sqrt(rePtr[k] * rePtr[k] + imPtr[k] * imPtr[k]) * edgeGain;
            magPtr[k] = val;
            if (val < minVal) minVal = val;
            if (val > maxVal) maxVal = val;
        }
    }

    // O(N) top-16 peak extraction (zero heap alloc, zero full sort; top 16 guarantees exact top 3 separated by >= 4 bins)
    struct BinPeak { int k; double v; };
    constexpr int kKeepMax = 16;
    BinPeak top[kKeepMax];
    int topCnt = 0;
    double topMinV = -1e300;
    int topMinPos = 0;

    const double floorThresh = unitDbv ? -100.0 : maxVal * 0.02;
    for (int k = 2; k + 2 < bins; ++k) {
        const double v = magPtr[k];
        if (v > floorThresh && v >= magPtr[k - 1] && v > magPtr[k + 1]) {
            if (topCnt < kKeepMax) {
                top[topCnt] = {k, v};
                if (topCnt == 0 || v < topMinV) { topMinV = v; topMinPos = topCnt; }
                ++topCnt;
            } else if (v > topMinV) {
                top[topMinPos] = {k, v};
                topMinV = top[0].v;
                topMinPos = 0;
                for (int m = 1; m < kKeepMax; ++m) {
                    if (top[m].v < topMinV) { topMinV = top[m].v; topMinPos = m; }
                }
            }
        }
    }
    std::sort(top, top + topCnt, [](const BinPeak &a, const BinPeak &b) { return a.v > b.v; });
    for (int ci = 0; ci < topCnt; ++ci) {
        const auto &c = top[ci];
        bool farEnough = true;
        for (const auto &p : res.peaks) {
            if (std::abs(p.freqHz - c.k * df) < 4.0 * df) {
                farEnough = false;
                break;
            }
        }
        if (!farEnough) continue;
        const double y0 = magPtr[c.k - 1];
        const double y1 = magPtr[c.k];
        const double y2 = magPtr[c.k + 1];
        const double denom = y0 - 2.0 * y1 + y2;
        double delta = 0.0;
        if (std::abs(denom) > 1e-12)
            delta = qBound(-0.5, 0.5 * (y0 - y2) / denom, 0.5);
        res.peaks.append({(c.k + delta) * df, c.v});
        if (res.peaks.size() >= 3) break;
    }

    res.valid = true;
    res.unitDbv = unitDbv;
    res.fftSize = n;
    res.inputPoints = copyCount;
    res.sampleRate = sampleRate;
    res.freqStepHz = df;
    res.nyquistHz = sampleRate * 0.5;
    if (unitDbv) {
        res.yMax = std::ceil((maxVal + 10.0) / 10.0) * 10.0;
        res.yMin = res.yMax - 120.0;
        res.unitLabel = QStringLiteral("dBV");
    } else {
        res.yMin = 0.0;
        res.yMax = maxVal > 1e-9 ? maxVal * 1.15 : 1.0;
        res.unitLabel = QStringLiteral("Vrms");
    }
    return res;
}

ScopeMeasureResult measureChannel(const QVector<double> &samples, double sampleRate)
{
    return measureChannel(samples, sampleRate, kMeasureMetricAllMask);
}

ScopeMeasureResult measureChannel(const QVector<double> &samples, double sampleRate, quint32 metricMask)
{
    ScopeMeasureResult r;
    const int n = samples.size();
    if (n <= 0) return r;

    const double * __restrict ptr = samples.constData();
    double mn = 0.0, mx = 0.0, sum = 0.0, sumSq = 0.0;
    ScopeSimd::minMaxSumSumSqF64(ptr, n, mn, mx, sum, sumSq);

    const double invN = 1.0 / double(n);
    r.valid = true;
    r.points = quint64(n);
    r.minV = mn;
    r.maxV = mx;
    r.meanV = sum * invN;
    r.vpp = mx - mn;
    const double meanSq = sumSq * invN;
    r.rmsV = std::sqrt(qMax(0.0, meanSq));
    const double acVar = qMax(0.0, meanSq - r.meanV * r.meanV);
    r.acRmsV = std::sqrt(acVar);

    const bool needEdge = (metricMask & kMeasureMetricEdgeMask) != 0u && sampleRate > 0.0;
    const bool needHist = needEdge || ((metricMask & kMeasureMetricHistMask) != 0u);
    if (!needHist) {
        r.vBase = mn;
        r.vTop = mx;
        return r;
    }

    estimateLevelsHistogram(ptr, n, mn, mx, &r.vBase, &r.vTop);
    const double amp = r.vTop - r.vBase;
    if (amp > 1e-9)
        r.overshootPct = qMax(0.0, (mx - r.vTop) / amp * 100.0);

    if (needEdge && amp > 1e-9) {
        const bool needRiseFall = (metricMask & ((1u << int(MeasureMetric::RiseTime)) |
                                                 (1u << int(MeasureMetric::FallTime)))) != 0u;
        const bool needWidths = (metricMask & ((1u << int(MeasureMetric::PosWidth)) |
                                               (1u << int(MeasureMetric::NegWidth)) |
                                               (1u << int(MeasureMetric::Duty)))) != 0u;
        const EdgeSummary es = analyzeEdgesFast(ptr, n, sampleRate, r.vBase, r.vTop,
                                                needRiseFall, needWidths);
        if (es.medianFreqHz > 0.0) {
            r.freqHz = es.medianFreqHz;
            r.periodSec = 1.0 / es.medianFreqHz;
        }
        r.posWidthSec = es.posWidthSec;
        r.negWidthSec = es.negWidthSec;
        if (r.posWidthSec > 0.0 && r.periodSec > 0.0)
            r.dutyPct = qBound(0.0, r.posWidthSec / r.periodSec * 100.0, 100.0);
        else if (r.posWidthSec > 0.0 && r.negWidthSec > 0.0)
            r.dutyPct = qBound(0.0, r.posWidthSec / (r.posWidthSec + r.negWidthSec) * 100.0, 100.0);
        r.riseTimeSec = es.riseTimeSec;
        r.fallTimeSec = es.fallTimeSec;
    }
    return r;
}

ScopeMeasureResult measureChannelRaw(const qint16 *raw, int count,
                                     const ChannelConditionParams &params,
                                     double sampleRate,
                                     quint32 metricMask,
                                     bool hasGlobalMean,
                                     double globalMeanCode)
{
    ScopeMeasureResult r;
    if (!raw || count <= 0) return r;

    if (params.coupling == CouplingMode::GND) {
        r.valid = true;
        r.points = quint64(count);
        return r;
    }

    // If hardware BW-limit filter is enabled, must condition to double first
    if (params.bwLimitHz > 0 && params.sampleRate > 0.0) {
        QVector<double> vals = conditionSamples(raw, count, params);
        return measureChannel(vals, sampleRate, metricMask);
    }

    // Zero-allocation AVX2 direct int16 stats pass!
    qint16 mnRaw = 0, mxRaw = 0;
    qint64 sumRaw = 0;
    quint64 sumSqRaw = 0;
    ScopeSimd::minMaxSumSumSqI16(raw, count, mnRaw, mxRaw, sumRaw, sumSqRaw);

    const double scale = effectiveScale(params);
    const bool softAc = (params.coupling == CouplingMode::AC && !params.hardwareAcApplied);
    const double meanCode = hasGlobalMean ? globalMeanCode : (double(sumRaw) / double(count));
    const double offset = softAc ? (-meanCode * scale) : params.offsetV;

    const double vA = double(mnRaw) * scale + offset;
    const double vB = double(mxRaw) * scale + offset;
    const double minV = qMin(vA, vB);
    const double maxV = qMax(vA, vB);
    const double invN = 1.0 / double(count);
    const double avgRaw = double(sumRaw) * invN;
    const double meanV = avgRaw * scale + offset;
    const double meanSqRaw = double(sumSqRaw) * invN;
    const double varRaw = qMax(0.0, meanSqRaw - avgRaw * avgRaw);
    const double acRmsV = std::sqrt(varRaw) * std::abs(scale);
    const double rmsV = std::sqrt(qMax(0.0, acRmsV * acRmsV + meanV * meanV));

    r.valid = true;
    r.points = quint64(count);
    r.minV = minV;
    r.maxV = maxV;
    r.meanV = meanV;
    r.vpp = maxV - minV;
    r.rmsV = rmsV;
    r.acRmsV = acRmsV;

    const bool needEdge = (metricMask & kMeasureMetricEdgeMask) != 0u && sampleRate > 0.0;
    const bool needHist = needEdge || ((metricMask & kMeasureMetricHistMask) != 0u);
    if (!needHist) {
        r.vBase = minV;
        r.vTop = maxV;
        return r;
    }

    estimateLevelsHistogramI16(raw, count, mnRaw, mxRaw, scale, offset, &r.vBase, &r.vTop);
    const double amp = r.vTop - r.vBase;
    if (amp > 1e-9)
        r.overshootPct = qMax(0.0, (maxV - r.vTop) / amp * 100.0);

    if (needEdge && amp > 1e-9) {
        // Compute edge timing directly on raw qint16 thresholds (zero double allocation!)
        const double invScale = 1.0 / scale;
        const bool inv = (scale < 0.0);
        const double th10 = r.vBase + 0.1 * amp;
        const double th50 = r.vBase + 0.5 * amp;
        const double th90 = r.vBase + 0.9 * amp;
        const double hyst = qMax(1e-9, amp * 0.08);
        const double loTh = th50 - hyst;
        const double hiTh = th50 + hyst;

        const double c10 = (th10 - offset) * invScale;
        const double c50 = (th50 - offset) * invScale;
        const double c90 = (th90 - offset) * invScale;
        const double cLo = (loTh - offset) * invScale;
        const double cHi = (hiTh - offset) * invScale;

        const bool needRiseFall = (metricMask & ((1u << int(MeasureMetric::RiseTime)) |
                                                 (1u << int(MeasureMetric::FallTime)))) != 0u;
        const bool needWidths = (metricMask & ((1u << int(MeasureMetric::PosWidth)) |
                                               (1u << int(MeasureMetric::NegWidth)) |
                                               (1u << int(MeasureMetric::Duty)))) != 0u;

        auto toVal = [&](qint16 s) -> double { return double(s) * scale + offset; };
        bool highState = toVal(raw[0]) >= th50;
        double last10Up = -1.0, last90Down = -1.0;
        std::vector<double> rising50;
        rising50.reserve(static_cast<size_t>(qMin(count / 8, 8192)));
        double riseSum = 0.0, fallSum = 0.0, posSum = 0.0, negSum = 0.0;
        int riseCnt = 0, fallCnt = 0, posCnt = 0, negCnt = 0;
        bool hasPendingRise = false, hasPendingFall = false;
        double pendingRiseT = 0.0, pendingFallT = 0.0;

        if (!inv) {
            const double pHi = cHi, pLo = cLo, p50 = c50, p10 = c10, p90 = c90;
            qint16 prev = raw[0];
            int lastEdgeIdx = 0;
            for (int i = 1; i < count; ++i) {
                const qint16 cur = raw[i];
                if (needRiseFall) {
                    if (prev < p10 && cur >= p10) last10Up = interpCrossing(double(prev), double(cur), p10, i - 1);
                    if (prev > p90 && cur <= p90) last90Down = interpCrossing(double(prev), double(cur), p90, i - 1);
                }
                if (!highState) {
                    if (prev < pHi && cur >= pHi) {
                        highState = true;
                        double t50 = interpCrossing(double(prev), double(cur), p50, i - 1);
                        for (int k = i; k > lastEdgeIdx; --k) {
                            if (raw[k - 1] <= p50 && raw[k] >= p50) {
                                t50 = interpCrossing(double(raw[k - 1]), double(raw[k]), p50, k - 1);
                                break;
                            }
                        }
                        lastEdgeIdx = i;
                        rising50.push_back(t50);
                        if (needWidths) {
                            if (hasPendingFall && t50 > pendingFallT) { negSum += (t50 - pendingFallT); ++negCnt; hasPendingFall = false; }
                            pendingRiseT = t50; hasPendingRise = true;
                        }
                    }
                } else {
                    if (prev > pLo && cur <= pLo) {
                        highState = false;
                        if (needWidths) {
                            double t50 = interpCrossing(double(prev), double(cur), p50, i - 1);
                            for (int k = i; k > lastEdgeIdx; --k) {
                                if (raw[k - 1] >= p50 && raw[k] <= p50) {
                                    t50 = interpCrossing(double(raw[k - 1]), double(raw[k]), p50, k - 1);
                                    break;
                                }
                            }
                            if (hasPendingRise && t50 > pendingRiseT) { posSum += (t50 - pendingRiseT); ++posCnt; hasPendingRise = false; }
                            pendingFallT = t50; hasPendingFall = true;
                        }
                        lastEdgeIdx = i;
                    }
                }
                if (needRiseFall) {
                    if (last10Up >= 0.0 && prev < p90 && cur >= p90) {
                        const double t90 = interpCrossing(double(prev), double(cur), p90, i - 1);
                        if (t90 > last10Up) { riseSum += (t90 - last10Up); ++riseCnt; }
                        last10Up = -1.0;
                    }
                    if (last90Down >= 0.0 && prev > p10 && cur <= p10) {
                        const double t10 = interpCrossing(double(prev), double(cur), p10, i - 1);
                        if (t10 > last90Down) { fallSum += (t10 - last90Down); ++fallCnt; }
                        last90Down = -1.0;
                    }
                }
                prev = cur;
            }
        } else {
            // Inverted channel: raw code decreases as voltage increases
            const double pHi = cHi, pLo = cLo, p50 = c50, p10 = c10, p90 = c90;
            qint16 prev = raw[0];
            int lastEdgeIdx = 0;
            for (int i = 1; i < count; ++i) {
                const qint16 cur = raw[i];
                if (needRiseFall) {
                    if (prev > p10 && cur <= p10) last10Up = interpCrossing(double(prev), double(cur), p10, i - 1);
                    if (prev < p90 && cur >= p90) last90Down = interpCrossing(double(prev), double(cur), p90, i - 1);
                }
                if (!highState) {
                    if (prev > pHi && cur <= pHi) {
                        highState = true;
                        double t50 = interpCrossing(double(prev), double(cur), p50, i - 1);
                        for (int k = i; k > lastEdgeIdx; --k) {
                            if (raw[k - 1] >= p50 && raw[k] <= p50) {
                                t50 = interpCrossing(double(raw[k - 1]), double(raw[k]), p50, k - 1);
                                break;
                            }
                        }
                        lastEdgeIdx = i;
                        rising50.push_back(t50);
                        if (needWidths) {
                            if (hasPendingFall && t50 > pendingFallT) { negSum += (t50 - pendingFallT); ++negCnt; hasPendingFall = false; }
                            pendingRiseT = t50; hasPendingRise = true;
                        }
                    }
                } else {
                    if (prev < pLo && cur >= pLo) {
                        highState = false;
                        if (needWidths) {
                            double t50 = interpCrossing(double(prev), double(cur), p50, i - 1);
                            for (int k = i; k > lastEdgeIdx; --k) {
                                if (raw[k - 1] <= p50 && raw[k] >= p50) {
                                    t50 = interpCrossing(double(raw[k - 1]), double(raw[k]), p50, k - 1);
                                    break;
                                }
                            }
                            if (hasPendingRise && t50 > pendingRiseT) { posSum += (t50 - pendingRiseT); ++posCnt; hasPendingRise = false; }
                            pendingFallT = t50; hasPendingFall = true;
                        }
                        lastEdgeIdx = i;
                    }
                }
                if (needRiseFall) {
                    if (last10Up >= 0.0 && prev > p90 && cur <= p90) {
                        const double t90 = interpCrossing(double(prev), double(cur), p90, i - 1);
                        if (t90 > last10Up) { riseSum += (t90 - last10Up); ++riseCnt; }
                        last10Up = -1.0;
                    }
                    if (last90Down >= 0.0 && prev < p10 && cur >= p10) {
                        const double t10 = interpCrossing(double(prev), double(cur), p10, i - 1);
                        if (t10 > last90Down) { fallSum += (t10 - last90Down); ++fallCnt; }
                        last90Down = -1.0;
                    }
                }
                prev = cur;
            }
        }

        if (rising50.size() >= 2) {
            const size_t m = rising50.size() - 1;
            std::vector<double> diffs(m);
            for (size_t i = 0; i < m; ++i)
                diffs[i] = rising50[i + 1] - rising50[i];
            const size_t mid = m / 2;
            std::nth_element(diffs.begin(), diffs.begin() + ptrdiff_t(mid), diffs.end());
            double med = diffs[mid];
            if ((m & 1u) == 0u) {
                const double loMax = *std::max_element(diffs.begin(), diffs.begin() + ptrdiff_t(mid));
                med = 0.5 * (loMax + med);
            }
            if (med > 0.0) {
                const double loLim = med * 0.8;
                const double hiLim = med * 1.2;
                double sumP = 0.0;
                int cntP = 0;
                for (double d : diffs) {
                    if (d >= loLim && d <= hiLim) { sumP += d; ++cntP; }
                }
                if (cntP > 0) {
                    r.freqHz = sampleRate * double(cntP) / sumP;
                    r.periodSec = 1.0 / r.freqHz;
                }
            }
        }
        if (posCnt > 0) r.posWidthSec = (posSum / double(posCnt)) / sampleRate;
        if (negCnt > 0) r.negWidthSec = (negSum / double(negCnt)) / sampleRate;
        if (r.posWidthSec > 0.0 && r.periodSec > 0.0)
            r.dutyPct = qBound(0.0, r.posWidthSec / r.periodSec * 100.0, 100.0);
        else if (r.posWidthSec > 0.0 && r.negWidthSec > 0.0)
            r.dutyPct = qBound(0.0, r.posWidthSec / (r.posWidthSec + r.negWidthSec) * 100.0, 100.0);
        if (riseCnt > 0) r.riseTimeSec = (riseSum / double(riseCnt)) / sampleRate;
        if (fallCnt > 0) r.fallTimeSec = (fallSum / double(fallCnt)) / sampleRate;
    }
    return r;
}

DualMeasureResult measureDual(const QVector<double> &samplesA,
                              const QVector<double> &samplesB,
                              double sampleRate)
{
    DualMeasureResult r;
    const int n = qMin(samplesA.size(), samplesB.size());
    if (n < 8 || sampleRate <= 0.0) return r;

    const double * __restrict pA = samplesA.constData();
    const double * __restrict pB = samplesB.constData();
    double minA = 0.0, maxA = 0.0, sA = 0.0, sqA = 0.0;
    double minB = 0.0, maxB = 0.0, sB = 0.0, sqB = 0.0;
    ScopeSimd::minMaxSumSumSqF64(pA, n, minA, maxA, sA, sqA);
    ScopeSimd::minMaxSumSumSqF64(pB, n, minB, maxB, sB, sqB);

    double baseA = minA, topA = maxA;
    double baseB = minB, topB = maxB;
    estimateLevelsHistogram(pA, n, minA, maxA, &baseA, &topA);
    estimateLevelsHistogram(pB, n, minB, maxB, &baseB, &topB);

    std::vector<double> risingA, risingB;
    const EdgeSummary esA = analyzeEdgesFast(pA, n, sampleRate, baseA, topA, false, false, &risingA);
    analyzeEdgesFast(pB, n, sampleRate, baseB, topB, false, false, &risingB);
    if (risingA.empty() || risingB.empty() || esA.medianFreqHz <= 0.0)
        return r;

    const double periodSamples = sampleRate / esA.medianFreqHz;
    std::vector<double> dts;
    dts.reserve(risingA.size());
    size_t jb = 0;
    const size_t nB = risingB.size();
    for (double tA : risingA) {
        while (jb + 1 < nB &&
               std::abs(risingB[jb + 1] - tA) <= std::abs(risingB[jb] - tA)) {
            ++jb;
        }
        double diff = std::remainder(risingB[jb] - tA, periodSamples);
        if (diff <= -0.5 * periodSamples) diff += periodSamples;
        dts.push_back(diff);
    }
    if (dts.empty()) return r;
    const size_t mid = dts.size() / 2;
    std::nth_element(dts.begin(), dts.begin() + ptrdiff_t(mid), dts.end());
    const double medianDiffSamples = dts[mid];

    r.valid = true;
    r.freqHz = esA.medianFreqHz;
    r.delaySec = medianDiffSamples / sampleRate;
    r.phaseDeg = (medianDiffSamples / periodSamples) * 360.0;
    return r;
}

bool measurePulseWidthAtIndex(const QVector<double> &samples, double sampleRate,
                              double centerIndex, double level,
                              bool positivePulse, double *outWidthUs)
{
    if (samples.size() < 4 || sampleRate <= 0.0) return false;
    const int n = samples.size();
    const int center = qBound(1, qRound(centerIndex), n - 2);
    const int ampLo = qMax(0, center - 512);
    const int ampHi = qMin(n, center + 512);
    double localMin = samples.at(ampLo);
    double localMax = samples.at(ampLo);
    for (int i = ampLo + 1; i < ampHi; ++i) {
        const double v = samples.at(i);
        if (v < localMin) localMin = v;
        if (v > localMax) localMax = v;
    }
    const double hyst = qMax(0.0, 0.025 * (localMax - localMin));
    auto sampleAt = [&](int idx) -> double { return samples.at(idx); };

    const int searchLo = qMax(0, center - 64);
    const int searchHi = qMin(n - 1, center + 64);
    const int preLo = qMax(0, searchLo - 64);

    QVector<double> startCrossings;
    QVector<int> confirmIndices;
    double startCross = -1.0;
    int startConfirmIdx = -1;
    if (findConfirmedCrossings(sampleAt, preLo, searchLo, searchHi, level, hyst,
                               !positivePulse, startCrossings, &confirmIndices)) {
        double bestDist = 1e9;
        for (int k = 0; k < startCrossings.size(); ++k) {
            const double d = std::abs(startCrossings.at(k) - centerIndex);
            if (d < bestDist) {
                bestDist = d;
                startCross = startCrossings.at(k);
                startConfirmIdx = confirmIndices.at(k);
            }
        }
    } else {
        double bestDist = 1e9;
        for (int i = qMax(1, searchLo); i <= searchHi; ++i) {
            const double v0 = samples.at(i - 1);
            const double v1 = samples.at(i);
            const bool match = positivePulse ? (v0 <= level && v1 > level)
                                             : (v0 >= level && v1 < level);
            if (!match) continue;
            const double c = interpCrossing(v0, v1, level, i - 1);
            const double dist = std::abs(c - centerIndex);
            if (dist < bestDist) {
                bestDist = dist;
                startCross = c;
                startConfirmIdx = i;
            }
        }
    }
    if (startCross < 0.0 || startConfirmIdx < 0) return false;

    const int endScanStart = qBound(1, startConfirmIdx, n - 1);
    bool endArmed = true;
    int endArmIdx = endScanStart;
    for (int i = endScanStart; i < n; ++i) {
        const double v = samples.at(i);
        if (positivePulse) {
            if (v >= level + hyst) {
                endArmed = true;
                endArmIdx = i;
            } else if (endArmed && v <= level - hyst) {
                const double endCross = fitTransitionCrossing(sampleAt, endArmIdx, i, level, true);
                if (endCross > startCross) {
                    if (outWidthUs)
                        *outWidthUs = (endCross - startCross) * 1000000.0 / sampleRate;
                    return true;
                }
                endArmed = false;
            }
        } else {
            if (v <= level - hyst) {
                endArmed = true;
                endArmIdx = i;
            } else if (endArmed && v >= level + hyst) {
                const double endCross = fitTransitionCrossing(sampleAt, endArmIdx, i, level, false);
                if (endCross > startCross) {
                    if (outWidthUs)
                        *outWidthUs = (endCross - startCross) * 1000000.0 / sampleRate;
                    return true;
                }
                endArmed = false;
            }
        }
    }
    return false;
}

double refineTriggerCrossing(const qint16 *raw, int count, int triggerPoint,
                             double pinScale, double offsetV, double levelPinV,
                             bool fallingPin, int halfWindow, bool *foundOut)
{
    if (foundOut) *foundOut = false;
    if (!raw || count < 4 || triggerPoint < 0 || triggerPoint >= count)
        return double(qMax(0, triggerPoint));

    const int ampLo = qMax(0, triggerPoint - 512);
    const int ampHi = qMin(count, triggerPoint + 512);
    double localMin = std::numeric_limits<double>::max();
    double localMax = std::numeric_limits<double>::lowest();
    for (int i = ampLo; i < ampHi; ++i) {
        const double v = double(raw[i]) * pinScale + offsetV;
        if (v < localMin) localMin = v;
        if (v > localMax) localMax = v;
    }
    const double localVpp = qMax(0.0, localMax - localMin);
    const double absLsb = std::abs(pinScale);
    const double minH = qMin(3.0 * absLsb, 0.15 * localVpp);
    const double maxH = qMax(minH, 0.15 * localVpp);
    const double h = (localVpp > 0.0) ? qBound(minH, 0.025 * localVpp, maxH) : 0.0;

    const int halfWin = qMax(1, halfWindow);
    const int lo = qMax(0, triggerPoint - halfWin);
    const int hi = qMin(count - 1, triggerPoint + halfWin);
    const int preLo = qMax(0, lo - 64);

    auto sampleAt = [&](int idx) -> double {
        return double(raw[idx]) * pinScale + offsetV;
    };

    QVector<double> crossings;
    findConfirmedCrossings(sampleAt, preLo, lo, hi, levelPinV, h, fallingPin, crossings);

    if (!crossings.isEmpty()) {
        double best = crossings.first();
        double bestDist = std::abs(best - double(triggerPoint));
        for (int k = 1; k < crossings.size(); ++k) {
            const double d = std::abs(crossings.at(k) - double(triggerPoint));
            if (d < bestDist) {
                bestDist = d;
                best = crossings.at(k);
            }
        }
        if (foundOut) *foundOut = true;
        return best;
    }

    // Fallback: single-step monotone threshold crossing when transition is smaller than hysteresis.
    double best = double(triggerPoint);
    double bestDist = 1e9;
    bool found = false;
    for (int i = qMax(1, lo); i <= hi; ++i) {
        const double v0 = sampleAt(i - 1);
        const double v1 = sampleAt(i);
        const bool match = fallingPin
            ? (v0 >= levelPinV && v1 <= levelPinV && v1 < v0)
            : (v0 <= levelPinV && v1 >= levelPinV && v1 > v0);
        if (!match) continue;
        const double c = interpCrossing(v0, v1, levelPinV, i - 1);
        const double d = std::abs(c - double(triggerPoint));
        if (d < bestDist) {
            bestDist = d;
            best = c;
            found = true;
        }
    }
    if (foundOut) *foundOut = found;
    return best;
}

QString metricName(MeasureMetric metric)
{
    switch (metric) {
    case MeasureMetric::Vpp:       return QStringLiteral("峰峰值");
    case MeasureMetric::Rms:       return QStringLiteral("有效值");
    case MeasureMetric::Mean:      return QStringLiteral("平均值");
    case MeasureMetric::Min:       return QStringLiteral("最小值");
    case MeasureMetric::Max:       return QStringLiteral("最大值");
    case MeasureMetric::Freq:      return QStringLiteral("频率");
    case MeasureMetric::Period:    return QStringLiteral("周期");
    case MeasureMetric::AcRms:     return QStringLiteral("交流RMS");
    case MeasureMetric::PosWidth:  return QStringLiteral("+脉宽");
    case MeasureMetric::NegWidth:  return QStringLiteral("-脉宽");
    case MeasureMetric::Duty:      return QStringLiteral("占空比");
    case MeasureMetric::RiseTime:  return QStringLiteral("上升时间");
    case MeasureMetric::FallTime:  return QStringLiteral("下降时间");
    case MeasureMetric::Overshoot: return QStringLiteral("正过冲");
    case MeasureMetric::Count:     break;
    }
    return {};
}

QString formatSiValue(double value, const QString &unit, int sigDigits)
{
    const double absVal = std::abs(value);
    if (absVal < 1e-12) return QStringLiteral("0 %1").arg(unit);
    if (unit == QStringLiteral("Hz") || unit == QStringLiteral("S/s")) {
        if (absVal >= 1e6) return QStringLiteral("%1 M%2").arg(value / 1e6, 0, 'g', sigDigits).arg(unit);
        if (absVal >= 1e3) return QStringLiteral("%1 k%2").arg(value / 1e3, 0, 'g', sigDigits).arg(unit);
        return QStringLiteral("%1 %2").arg(value, 0, 'g', sigDigits).arg(unit);
    }
    if (unit == QStringLiteral("s")) {
        if (absVal >= 1.0)  return QStringLiteral("%1 s").arg(value, 0, 'g', sigDigits);
        if (absVal >= 1e-3) return QStringLiteral("%1 ms").arg(value * 1e3, 0, 'g', sigDigits);
        if (absVal >= 1e-6) return QStringLiteral("%1 µs").arg(value * 1e6, 0, 'g', sigDigits);
        return QStringLiteral("%1 ns").arg(value * 1e9, 0, 'g', sigDigits);
    }
    if (absVal < 1e-3) return QStringLiteral("%1 µ%2").arg(value * 1e6, 0, 'g', sigDigits).arg(unit);
    if (absVal < 1.0)  return QStringLiteral("%1 m%2").arg(value * 1e3, 0, 'g', sigDigits).arg(unit);
    return QStringLiteral("%1 %2").arg(value, 0, 'g', sigDigits).arg(unit);
}

QString formatMetricValue(MeasureMetric metric, double value, bool hasValue, const QString &unit)
{
    if (!hasValue) return QStringLiteral("--");
    switch (metric) {
    case MeasureMetric::Freq:
        return formatSiValue(value, QStringLiteral("Hz"), 4);
    case MeasureMetric::Period:
    case MeasureMetric::PosWidth:
    case MeasureMetric::NegWidth:
    case MeasureMetric::RiseTime:
    case MeasureMetric::FallTime:
        return formatSiValue(value, QStringLiteral("s"), 4);
    case MeasureMetric::Duty:
    case MeasureMetric::Overshoot:
        return QStringLiteral("%1 %").arg(value, 0, 'f', 2);
    case MeasureMetric::Vpp:
    case MeasureMetric::Rms:
    case MeasureMetric::Mean:
    case MeasureMetric::Min:
    case MeasureMetric::Max:
    case MeasureMetric::AcRms:
        return formatSiValue(value, unit, 4);
    case MeasureMetric::Count:
        break;
    }
    return QString::number(value, 'g', 4);
}

namespace {
struct EdgeFreqEstimate {
    double freqHz = 0.0;
    double inlierRatio = 0.0;
    int periodCount = 0;
};

EdgeFreqEstimate estimateRobustEdgeFreq(const QVector<double> &samples, double sampleRate,
                                        double midLevel, double amp)
{
    EdgeFreqEstimate out;
    const int n = samples.size();
    if (n < 8 || sampleRate <= 0.0 || amp <= 1e-9) return out;

    const double * __restrict sPtr = samples.constData();
    const double hyst = qMax(1e-9, amp * 0.16);
    const double loTh = midLevel - hyst;
    const double hiTh = midLevel + hyst;

    bool armed = sPtr[0] <= loTh;
    std::vector<double> rising;
    rising.reserve(static_cast<size_t>(qMin(n / 4, 4096)));

    int i = 1;
    while (i < n) {
        if (!armed) {
            i = ScopeSimd::findFirstLeF64(sPtr, i, n, loTh);
            if (i >= n) break;
            armed = true;
            ++i;
        } else {
            i = ScopeSimd::findFirstGeF64(sPtr, i, n, hiTh);
            if (i >= n) break;
            double t50 = interpCrossing(sPtr[i - 1], sPtr[i], midLevel, i - 1);
            const int kLim = i > 32 ? i - 32 : 0;
            for (int k = i; k > kLim; --k) {
                const double a = sPtr[k - 1];
                const double b = sPtr[k];
                if (a <= midLevel && b >= midLevel) {
                    t50 = interpCrossing(a, b, midLevel, k - 1);
                    break;
                }
            }
            rising.push_back(t50);
            armed = false;
            ++i;
        }
    }

    if (rising.size() < 2) return out;
    std::vector<double> periods;
    periods.reserve(rising.size() - 1);
    for (size_t i = 1; i < rising.size(); ++i) {
        const double d = rising[i] - rising[i - 1];
        if (d > 1.0) periods.push_back(d);
    }
    if (periods.empty()) return out;

    const size_t midIdx = periods.size() / 2;
    std::nth_element(periods.begin(), periods.begin() + ptrdiff_t(midIdx), periods.end());
    double med = periods[midIdx];
    if ((periods.size() & 1u) == 0u) {
        const double loMax = *std::max_element(periods.begin(), periods.begin() + ptrdiff_t(midIdx));
        med = 0.5 * (loMax + med);
    }
    if (med <= 1.0) return out;

    const double loLim = med * 0.80;
    const double hiLim = med * 1.20;
    double sumP = 0.0;
    int okCnt = 0;
    for (double d : periods) {
        if (d >= loLim && d <= hiLim) {
            sumP += d;
            ++okCnt;
        }
    }
    if (okCnt <= 0) return out;
    out.periodCount = okCnt;
    out.inlierRatio = double(okCnt) / double(periods.size());
    out.freqHz = sampleRate * double(okCnt) / sumP;
    return out;
}

bool estimateFftDominantFreq(const double *data, int len, double sampleRate,
                             double &outFreqHz, double &outSnr)
{
    outFreqHz = 0.0;
    outSnr = 0.0;
    if (!data || len < 64 || sampleRate <= 0.0) return false;

    int fftN = 64;
    const int cap = qMin(len, 16384);
    while ((fftN << 1) <= cap) fftN <<= 1;

    const double *src = data + (len - fftN);
    double mnD = 0.0, mxD = 0.0, sum = 0.0, sqD = 0.0;
    ScopeSimd::minMaxSumSumSqF64(src, fftN, mnD, mxD, sum, sqD);
    const double mean = sum / double(fftN);

    const auto cw = getCachedWindow(FftWindow::Hann, fftN);
    thread_local std::vector<double> tlRe;
    thread_local std::vector<double> tlIm;
    fftRealWindowedToHalfComplex(src, fftN, fftN, mean, cw->weights.data(), tlRe, tlIm);

    const int half = fftN / 2;
    if (half < 8) return false;

    thread_local std::vector<double> pwr;
    pwr.resize(static_cast<size_t>(half));
    const double * __restrict rePtr = tlRe.data();
    const double * __restrict imPtr = tlIm.data();
    double * __restrict pwrPtr = pwr.data();

    int bestBin = 2;
    double bestPwr = -1.0;
    for (int k = 2; k < half; ++k) {
        const double p = rePtr[k] * rePtr[k] + imPtr[k] * imPtr[k];
        pwrPtr[k] = p;
        if (p > bestPwr) {
            bestPwr = p;
            bestBin = k;
        }
    }
    if (bestPwr <= 1e-24) return false;

    thread_local std::vector<double> sorted;
    sorted.assign(pwr.begin() + 2, pwr.begin() + half);
    const size_t medPos = sorted.size() / 2;
    std::nth_element(sorted.begin(), sorted.begin() + ptrdiff_t(medPos), sorted.end());
    const double medPwr = qMax(1e-24, sorted[medPos]);
    outSnr = bestPwr / medPwr;

    double binRefined = double(bestBin);
    if (bestBin > 2 && bestBin + 1 < half) {
        const double a = std::log(qMax(1e-24, pwrPtr[bestBin - 1]));
        const double b = std::log(qMax(1e-24, pwrPtr[bestBin]));
        const double c = std::log(qMax(1e-24, pwrPtr[bestBin + 1]));
        const double denom = (a - 2.0 * b + c);
        if (std::fabs(denom) > 1e-12) {
            const double delta = qBound(-0.5, 0.5 * (a - c) / denom, 0.5);
            binRefined += delta;
        }
    }
    outFreqHz = binRefined * sampleRate / double(fftN);
    return (outFreqHz > 0.0 && outFreqHz <= sampleRate * 0.48);
}
} // namespace

AutosetAnalysis analyzeForAutoset(const QVector<double> &samples,
                                  double sampleRate,
                                  double channelRangeVpp)
{
    AutosetAnalysis a;
    const int n = samples.size();
    if (n < 4) return a;

    // Skip wasted analyzeEdges() inside measureChannel — Autoset uses estimateRobustEdgeFreq + FFT
    const ScopeMeasureResult m = measureChannel(samples, sampleRate, kMeasureMetricAmpMask | kMeasureMetricHistMask);
    if (!m.valid) return a;

    a.valid = true;
    a.minV = m.minV;
    a.maxV = m.maxV;
    a.meanV = m.meanV;
    a.midV = 0.5 * (m.minV + m.maxV);
    a.vpp = m.vpp;
    a.acRmsV = m.acRmsV;
    a.vBase = m.vBase;
    a.vTop = m.vTop;
    const double levelSpan = m.vTop - m.vBase;
    a.trigLevelV = (levelSpan >= m.vpp * 0.25) ? (0.5 * (m.vBase + m.vTop)) : a.midV;
    a.spanMs = (sampleRate > 0.0) ? (double(n) * 1000.0 / sampleRate) : 0.0;

    // 1. Hardware clip / rail saturation check (skip scan completely if peak < railTh!)
    if (channelRangeVpp > 0.0) {
        const double railTh = channelRangeVpp * 0.975;
        if (qMax(std::fabs(a.minV), std::fabs(a.maxV)) >= railTh) {
            const double * __restrict sPtr = samples.constData();
            int railHits = 0;
            const int needHits = qMax(2, n / 500);
            for (int i = 0; i < n; ++i) {
                if (std::fabs(sPtr[i]) >= railTh && ++railHits >= needHits) {
                    a.clipped = true;
                    break;
                }
            }
        }
    }

    if (sampleRate <= 0.0 || n < 16) return a;

    // 2. Reject open-circuit noise / flat DC before running periodicity estimators
    const double minAcVpp = (channelRangeVpp > 0.0)
        ? qMax(0.003, channelRangeVpp * 0.004) : 0.003;
    const double minAcRms = minAcVpp * 0.12;
    if (a.vpp < minAcVpp || a.acRmsV < minAcRms) {
        return a;
    }

    // 3. Dual-engine frequency detection: robust Schmitt edges + anti-aliased FFT cross-check
    const double ampForEdges = qMax(levelSpan, a.vpp * 0.5);
    const EdgeFreqEstimate rawEdge = estimateRobustEdgeFreq(samples, sampleRate, a.trigLevelV, ampForEdges);

    EdgeFreqEstimate smoothEdge;
    if (rawEdge.periodCount < 2 || rawEdge.inlierRatio < 0.70) {
        const int boxW = qBound(3, n / 256, 25);
        const QVector<double> smoothed = applyHiRes(samples, boxW);
        smoothEdge = estimateRobustEdgeFreq(smoothed, sampleRate, a.trigLevelV, ampForEdges);
    }

    double fftFreq = 0.0, fftSnr = 0.0;
    estimateFftDominantFreq(samples.constData(), n, sampleRate, fftFreq, fftSnr);

    // If buffer > 16384 points, also run an anti-aliased decimated FFT over the full capture
    if (n > 16384) {
        const int targetN = 4096;
        const int step = qMax(2, n / targetN);
        const int decLen = n / step;
        std::vector<double> dec(static_cast<size_t>(decLen));
        const double * __restrict sPtr = samples.constData();
        double * __restrict dPtr = dec.data();
        const double invStep = 1.0 / double(step);
        for (int i = 0; i < decLen; ++i) {
            double s = 0.0;
            const double * __restrict blk = sPtr + i * step;
            for (int k = 0; k < step; ++k) s += blk[k];
            dPtr[i] = s * invStep;
        }
        double lfFreq = 0.0, lfSnr = 0.0;
        if (estimateFftDominantFreq(dPtr, decLen, sampleRate / double(step), lfFreq, lfSnr)) {
            if (lfSnr >= 25.0 && (fftSnr < 25.0 || lfSnr > fftSnr * 1.15)) {
                fftFreq = lfFreq;
                fftSnr = lfSnr;
            }
        }
    }
    a.snrLinear = fftSnr;

    const double minDetectableHz = (sampleRate / double(n)) * 1.15;
    const double maxDetectableHz = sampleRate * 0.45;
    auto validFreq = [&](double f) {
        return std::isfinite(f) && f >= minDetectableHz && f <= maxDetectableHz;
    };

    const bool rawEdgeOk = validFreq(rawEdge.freqHz) &&
                           ((rawEdge.periodCount >= 2 && rawEdge.inlierRatio >= 0.60) ||
                            (rawEdge.periodCount == 1 && fftSnr >= 20.0));
    const bool smoothEdgeOk = validFreq(smoothEdge.freqHz) &&
                              ((smoothEdge.periodCount >= 2 && smoothEdge.inlierRatio >= 0.65) ||
                               (smoothEdge.periodCount == 1 && fftSnr >= 20.0));
    const bool fftOk = validFreq(fftFreq) && fftSnr >= 25.0;

    double chosenHz = 0.0;
    if (rawEdgeOk && fftOk) {
        const double ratio = rawEdge.freqHz / fftFreq;
        if (ratio >= 0.85 && ratio <= 1.18) {
            chosenHz = rawEdge.freqHz;
        } else if (ratio > 1.8) {
            // Raw edges likely double-triggered on HF noise; prefer smoothed edges or FFT fundamental
            if (smoothEdgeOk && smoothEdge.freqHz / fftFreq >= 0.85 && smoothEdge.freqHz / fftFreq <= 1.18)
                chosenHz = smoothEdge.freqHz;
            else
                chosenHz = fftFreq;
        } else if (rawEdge.inlierRatio >= 0.80 && rawEdge.periodCount >= 2) {
            // Narrow pulse whose harmonic had a slightly larger FFT bin than fundamental
            chosenHz = rawEdge.freqHz;
        } else {
            chosenHz = fftFreq;
        }
    } else if (rawEdgeOk) {
        // Require either high edge consistency or clean waveform contrast (reject pure white noise)
        if (rawEdge.inlierRatio >= 0.72 && (rawEdge.periodCount >= 2 || a.acRmsV >= a.vpp * 0.22))
            chosenHz = rawEdge.freqHz;
    } else if (smoothEdgeOk && fftOk) {
        const double ratio = smoothEdge.freqHz / fftFreq;
        chosenHz = (ratio >= 0.85 && ratio <= 1.18) ? smoothEdge.freqHz : fftFreq;
    } else if (fftOk) {
        chosenHz = fftFreq;
    } else if (smoothEdgeOk && smoothEdge.inlierRatio >= 0.78 && smoothEdge.periodCount >= 2) {
        chosenHz = smoothEdge.freqHz;
    }

    if (chosenHz > 0.0) {
        a.hasPeriodic = true;
        a.freqHz = chosenHz;
        const double normAmp = (channelRangeVpp > 0.0) ? (a.vpp / channelRangeVpp) : a.vpp;
        const double consistencyBonus = rawEdgeOk ? (0.5 + rawEdge.inlierRatio) : 0.6;
        a.qualityScore = qMax(0.01, normAmp) * consistencyBonus * (1.0 + std::log10(1.0 + qMax(0.0, fftSnr)));
    }
    return a;
}

double snapAutosetVerticalScale(double vpp, double targetDivs)
{
    static const double kVSeq[] = {
        0.001, 0.002, 0.005,
        0.01,  0.02,  0.05,
        0.1,   0.2,   0.5,
        1.0,   2.0,   5.0,
        10.0,  20.0,  50.0,
        100.0, 200.0, 500.0,
        1000.0, 2000.0, 5000.0
    };
    const double safeDivs = qMax(0.5, targetDivs);
    const double needed = qMax(1e-6, vpp / safeDivs);
    for (double v : kVSeq) {
        if (v >= needed * 0.999) return v;
    }
    return kVSeq[sizeof(kVSeq) / sizeof(kVSeq[0]) - 1];
}

double snapAutosetTimeScaleMs(double periodMs, double sampleRate, double targetCycles)
{
    static const double kTSeq[] = {
        0.00001, 0.00002, 0.00005,
        0.0001,  0.0002,  0.0005,
        0.001,   0.002,   0.005,
        0.01,    0.02,    0.05,
        0.1,     0.2,     0.5,
        1.0,     2.0,     5.0,
        10.0,    20.0,    50.0,
        100.0,   200.0,   500.0,
        1000.0,  2000.0,  5000.0, 10000.0
    };
    const double cycles = qBound(1.0, targetCycles, 10.0);
    double needed = qMax(1e-6, (periodMs * cycles) / 10.0);
    if (sampleRate > 0.0) {
        // Keep at least 2 samples per division so AutoSet never zooms into empty sub-sample space
        const double minForRate = 2000.0 / sampleRate;
        if (needed < minForRate) needed = minForRate;
    }
    for (double t : kTSeq) {
        if (t >= needed * 0.999) return t;
    }
    return kTSeq[sizeof(kTSeq) / sizeof(kTSeq[0]) - 1];
}

QString continuityAnomalyKindName(ContinuityAnomalyKind kind)
{
    switch (kind) {
    case ContinuityAnomalyKind::StepJump:      return QStringLiteral("幅值跳变");
    case ContinuityAnomalyKind::SlopeBreak:    return QStringLiteral("斜率/相位折点");
    case ContinuityAnomalyKind::FlatlineStuck: return QStringLiteral("异常平直卡死");
    }
    return QStringLiteral("未知异常");
}

ContinuityChannelSummary analyzeContinuity(const QVector<double> &samples,
                                           double sampleRateHz,
                                           double channelRangeV,
                                           const ContinuityCheckOptions &options,
                                           int channel,
                                           const QString &channelName,
                                           const QString &unit,
                                           QVector<ContinuityEvent> *outEvents,
                                           quint64 baseSampleIndex,
                                           double timeBaseOffsetMs,
                                           qint64 baseUtcEpochNs)
{
    ContinuityStreamAnalyzer analyzer;
    analyzer.configure(channel, channelName, unit, sampleRateHz, channelRangeV, options,
                       timeBaseOffsetMs, baseUtcEpochNs, baseSampleIndex);
    if (!samples.isEmpty()) {
        const int calN = qMin(samples.size(), qMax(1024, options.calibrationMaxSamples));
        analyzer.feedCalibration(samples.constData(), calN);
        analyzer.finalizeCalibration();
        analyzer.feedScanChunk(samples.constData(), samples.size(), baseSampleIndex);
        analyzer.finalizeScan();
    } else {
        analyzer.finalizeCalibration();
        analyzer.finalizeScan();
    }
    if (outEvents) *outEvents = analyzer.events();
    return analyzer.summary();
}

} // namespace ScopeDsp

void ContinuityStreamAnalyzer::configure(int channel, const QString &channelName, const QString &unit,
                                         double sampleRateHz, double channelRangeV,
                                         const ContinuityCheckOptions &options,
                                         double timeBaseOffsetMs,
                                         qint64 baseUtcEpochNs,
                                         quint64 baseTimeSampleIndex)
{
    m_opts = options;
    m_opts.flatlineMinRun = qMax(8, m_opts.flatlineMinRun);
    m_opts.maxEventsPerChannel = qMax(1, m_opts.maxEventsPerChannel);
    m_opts.calibrationMaxSamples = qMax(1024, m_opts.calibrationMaxSamples);

    m_summary = ContinuityChannelSummary{};
    m_summary.channel = channel;
    m_summary.channelName = channelName.isEmpty() ? QStringLiteral("CH%1").arg(channel) : channelName;
    m_summary.unit = unit.isEmpty() ? QStringLiteral("V") : unit;
    m_events.clear();

    m_sampleRateHz = (sampleRateHz > 0.0 && std::isfinite(sampleRateHz)) ? sampleRateHz : 0.0;
    m_channelRangeV = (channelRangeV > 0.0 && std::isfinite(channelRangeV)) ? channelRangeV : 0.0;
    m_timeBaseOffsetMs = std::isfinite(timeBaseOffsetMs) ? timeBaseOffsetMs : 0.0;
    m_baseUtcEpochNs = baseUtcEpochNs;
    m_baseTimeSampleIndex = baseTimeSampleIndex;

    m_calibrated = false;
    m_calHasPrev1 = false;
    m_calHasPrev2 = false;
    m_calPrev1 = 0.0;
    m_calPrev2 = 0.0;
    m_calMin = 0.0;
    m_calMax = 0.0;
    m_calHasMinMax = false;
    m_calD1.clear();
    m_calE2.clear();

    m_hasPrev1 = false;
    m_hasPrev2 = false;
    m_prev1 = 0.0;
    m_prev2 = 0.0;
    m_hasIntBridge = false;
    m_prev1Raw = 0;
    m_prev2Raw = 0;
    m_flatValRaw = 0;
    m_hasMinMax = false;
    m_hasLastAnomaly = false;
    m_lastAnomalyKind = ContinuityAnomalyKind::StepJump;
    m_lastAnomalyIdx = 0;
    m_lastStepStartIdx = 0;
    m_lastStepMaxAbsDelta = 0.0;
    m_lastStepHasStoredEvent = false;
    m_hasLastSpacedAnomaly = false;
    m_lastSpacedAnomalyIdx = 0;

    m_flatVal = 0.0;
    m_flatStartIdx = 0;
    m_flatRun = 0;
    m_spacingHist.clear();
}

void ContinuityStreamAnalyzer::feedCalibration(const double *samples, int count)
{
    if (!samples || count <= 0 || m_calibrated) return;
    const size_t maxCap = size_t(m_opts.calibrationMaxSamples);
    if (m_calD1.empty()) {
        const size_t reserveN = std::min(maxCap, size_t(count));
        m_calD1.reserve(reserveN);
        m_calE2.reserve(reserveN);
    }
    for (int i = 0; i < count; ++i) {
        const double v = samples[i];
        if (!std::isfinite(v)) continue;
        if (!m_calHasMinMax) {
            m_calMin = m_calMax = v;
            m_calHasMinMax = true;
        } else {
            if (v < m_calMin) m_calMin = v;
            if (v > m_calMax) m_calMax = v;
        }
        if (m_calHasPrev1 && m_calD1.size() < maxCap) {
            m_calD1.push_back(std::fabs(v - m_calPrev1));
            if (m_calHasPrev2 && m_calE2.size() < maxCap) {
                const double pred = 2.0 * m_calPrev1 - m_calPrev2;
                m_calE2.push_back(std::fabs(v - pred));
            }
        }
        m_calPrev2 = m_calPrev1;
        m_calHasPrev2 = m_calHasPrev1;
        m_calPrev1 = v;
        m_calHasPrev1 = true;
    }
}

void ContinuityStreamAnalyzer::feedCalibrationInt16(const qint16 *samples, int count,
                                                    double scale, double offset)
{
    if (!samples || count <= 0 || m_calibrated) return;
    const size_t maxCap = size_t(m_opts.calibrationMaxSamples);
    if (m_calD1.empty()) {
        const size_t reserveN = std::min(maxCap, size_t(count));
        m_calD1.reserve(reserveN);
        m_calE2.reserve(reserveN);
    }
    const double absScale = std::fabs(scale);
    for (int i = 0; i < count; ++i) {
        const double v = double(samples[i]) * scale + offset;
        if (!m_calHasMinMax) {
            m_calMin = m_calMax = v;
            m_calHasMinMax = true;
        } else {
            if (v < m_calMin) m_calMin = v;
            if (v > m_calMax) m_calMax = v;
        }
        if (m_calHasPrev1 && m_calD1.size() < maxCap) {
            m_calD1.push_back(std::fabs(v - m_calPrev1));
            if (m_calHasPrev2 && m_calE2.size() < maxCap) {
                const double pred = 2.0 * m_calPrev1 - m_calPrev2;
                m_calE2.push_back(std::fabs(v - pred));
            }
        }
        m_calPrev2 = m_calPrev1;
        m_calHasPrev2 = m_calHasPrev1;
        m_calPrev1 = v;
        m_calHasPrev1 = true;
    }
    Q_UNUSED(absScale);
}

void ContinuityStreamAnalyzer::finalizeCalibration()
{
    if (m_calibrated) return;
    m_calibrated = true;

    auto percentile = [](std::vector<double> &vec, double frac) -> double {
        if (vec.empty()) return 0.0;
        const size_t idx = std::min(vec.size() - 1,
                                    size_t(std::floor(frac * double(vec.size() - 1))));
        std::nth_element(vec.begin(), vec.begin() + ptrdiff_t(idx), vec.end());
        return vec[idx];
    };

    const double p99D1 = percentile(m_calD1, 0.99);
    const double p99E2 = percentile(m_calE2, 0.99);
    std::vector<double>().swap(m_calD1);
    std::vector<double>().swap(m_calE2);

    const double calVpp = m_calHasMinMax ? qMax(0.0, m_calMax - m_calMin) : 0.0;
    const double rangeFloor = (m_channelRangeV > 0.0) ? (m_channelRangeV * 0.002) : 0.0;

    double stepMult = 3.5;
    double slopeMult = 5.0;
    double vppStepFrac = 0.04;
    double vppSlopeFrac = 0.004;
    switch (m_opts.sensitivity) {
    case ContinuitySensitivity::Strict:
        stepMult = 2.6;
        slopeMult = 3.6;
        vppStepFrac = 0.025;
        vppSlopeFrac = 0.003;
        break;
    case ContinuitySensitivity::Standard:
        stepMult = 3.5;
        slopeMult = 5.0;
        vppStepFrac = 0.04;
        vppSlopeFrac = 0.004;
        break;
    case ContinuitySensitivity::Relaxed:
        stepMult = 5.0;
        slopeMult = 7.5;
        vppStepFrac = 0.07;
        vppSlopeFrac = 0.008;
        break;
    case ContinuitySensitivity::Custom:
        stepMult = 3.5;
        slopeMult = 5.0;
        vppStepFrac = 0.04;
        vppSlopeFrac = 0.004;
        break;
    }

    m_summary.baselineStepP99 = p99D1;
    m_summary.baselineResidualP99 = p99E2;
    if (m_opts.sensitivity == ContinuitySensitivity::Custom) {
        m_summary.stepThresholdV = qMax(1e-6, m_opts.customStepThresholdV);
    } else {
        m_summary.stepThresholdV = qMax(qMax(1e-6, rangeFloor),
                                        qMax(stepMult * p99D1, calVpp * vppStepFrac));
    }
    m_summary.slopeThresholdV = qMax(qMax(1e-6, rangeFloor * 0.5),
                                     qMax(slopeMult * p99E2, calVpp * vppSlopeFrac));
}

void ContinuityStreamAnalyzer::resetContinuityBridge()
{
    flushFlatlineRun();
    m_hasPrev1 = false;
    m_hasPrev2 = false;
    m_hasIntBridge = false;
    m_flatRun = 0;
}

double ContinuityStreamAnalyzer::sampleIndexToTimeMs(quint64 idx) const
{
    if (m_sampleRateHz <= 0.0) return m_timeBaseOffsetMs;
    const double deltaPts = (idx >= m_baseTimeSampleIndex)
        ? double(idx - m_baseTimeSampleIndex)
        : -double(m_baseTimeSampleIndex - idx);
    return m_timeBaseOffsetMs + deltaPts * 1000.0 / m_sampleRateHz;
}

qint64 ContinuityStreamAnalyzer::sampleIndexToUtcNs(quint64 idx) const
{
    if (m_baseUtcEpochNs < 0 || m_sampleRateHz <= 0.0) return -1;
    const double deltaPts = (idx >= m_baseTimeSampleIndex)
        ? double(idx - m_baseTimeSampleIndex)
        : -double(m_baseTimeSampleIndex - idx);
    const double deltaNs = deltaPts * (1e9 / m_sampleRateHz);
    return m_baseUtcEpochNs + qint64(std::llround(deltaNs));
}

bool ContinuityStreamAnalyzer::recordAnomaly(ContinuityAnomalyKind kind, quint64 sampleIndex,
                                             double prevVal, double currVal, double stepDelta,
                                             double residual, quint32 runLength)
{
    switch (kind) {
    case ContinuityAnomalyKind::StepJump:      ++m_summary.stepJumpCount; break;
    case ContinuityAnomalyKind::SlopeBreak:    ++m_summary.slopeBreakCount; break;
    case ContinuityAnomalyKind::FlatlineStuck: ++m_summary.flatlineCount; break;
    }

    quint64 gap = 0;
    if (kind != ContinuityAnomalyKind::FlatlineStuck) {
        if (m_hasLastSpacedAnomaly && sampleIndex > m_lastSpacedAnomalyIdx) {
            gap = sampleIndex - m_lastSpacedAnomalyIdx;
            if (m_spacingHist.size() < 4096 || m_spacingHist.contains(gap))
                m_spacingHist[gap] = m_spacingHist.value(gap, 0) + 1;
            ++m_summary.totalSpacings;
        }
        m_lastSpacedAnomalyIdx = sampleIndex;
        m_hasLastSpacedAnomaly = true;
    }

    if (m_events.size() < m_opts.maxEventsPerChannel) {
        ContinuityEvent ev;
        ev.channel = m_summary.channel;
        ev.channelName = m_summary.channelName;
        ev.unit = m_summary.unit;
        ev.kind = kind;
        ev.sampleIndex = sampleIndex;
        ev.timeMs = sampleIndexToTimeMs(sampleIndex);
        ev.utcEpochNs = sampleIndexToUtcNs(sampleIndex);
        ev.prevValue = prevVal;
        ev.currValue = currVal;
        ev.stepDelta = stepDelta;
        ev.predictedResidual = residual;
        ev.gapFromPrevPts = gap;
        ev.runLength = runLength;
        m_events.append(ev);
        return true;
    } else {
        m_summary.eventsTruncated = true;
        return false;
    }
}

void ContinuityStreamAnalyzer::flushFlatlineRun()
{
    if (!m_opts.detectFlatline || m_flatRun < quint32(m_opts.flatlineMinRun)) {
        m_flatRun = 0;
        return;
    }
    const double refMin = m_calHasMinMax ? qMin(m_calMin, m_hasMinMax ? m_summary.minV : m_calMin)
                                         : (m_hasMinMax ? m_summary.minV : 0.0);
    const double refMax = m_calHasMinMax ? qMax(m_calMax, m_hasMinMax ? m_summary.maxV : m_calMax)
                                         : (m_hasMinMax ? m_summary.maxV : 0.0);
    const double refVpp = qMax(0.0, refMax - refMin);
    const double vppFloor = qMax(0.02, m_channelRangeV * 0.005);
    // 排除纯直流通道及幅值饱和/方波高低电平平台（仅报告处于波形内部区间的持续死值）
    const double margin = 0.02 * refVpp;
    if (refVpp >= vppFloor && m_flatVal > refMin + margin && m_flatVal < refMax - margin) {
        recordAnomaly(ContinuityAnomalyKind::FlatlineStuck, m_flatStartIdx,
                      m_flatVal, m_flatVal, 0.0, 0.0, m_flatRun);
    }
    m_flatRun = 0;
}

void ContinuityStreamAnalyzer::feedScanChunk(const double *samples, int count, quint64 chunkFirstSampleIndex)
{
    if (!samples || count <= 0) return;
    if (!m_calibrated) finalizeCalibration();

    const double stepTh = m_summary.stepThresholdV;
    const double slopeTh = m_summary.slopeThresholdV;
    const bool checkSlope = m_opts.detectSlopeBreak;
    const bool checkFlat = m_opts.detectFlatline;

    for (int i = 0; i < count; ++i) {
        const double v = samples[i];
        const quint64 idx = chunkFirstSampleIndex + quint64(i);
        if (!std::isfinite(v)) {
            resetContinuityBridge();
            continue;
        }

        ++m_summary.totalSamples;
        if (!m_hasMinMax) {
            m_summary.minV = m_summary.maxV = v;
            m_hasMinMax = true;
        } else {
            if (v < m_summary.minV) m_summary.minV = v;
            if (v > m_summary.maxV) m_summary.maxV = v;
        }

        if (checkFlat) {
            if (m_flatRun == 0) {
                m_flatVal = v;
                m_flatStartIdx = idx;
                m_flatRun = 1;
            } else if (std::fabs(v - m_flatVal) <= 1e-12) {
                ++m_flatRun;
            } else {
                flushFlatlineRun();
                m_flatVal = v;
                m_flatStartIdx = idx;
                m_flatRun = 1;
            }
        }

        if (m_hasPrev1) {
            const double d1 = v - m_prev1;
            const double absD1 = std::fabs(d1);
            if (absD1 > m_summary.maxAbsStepV) m_summary.maxAbsStepV = absD1;

            double e2 = 0.0;
            double absE2 = 0.0;
            if (m_hasPrev2) {
                e2 = v - (2.0 * m_prev1 - m_prev2);
                absE2 = std::fabs(e2);
                if (absE2 > m_summary.maxAbsResidualV) m_summary.maxAbsResidualV = absE2;
            }

            if (absD1 > stepTh) {
                if (m_hasLastAnomaly && idx <= m_lastAnomalyIdx + 2 &&
                    m_lastAnomalyKind == ContinuityAnomalyKind::StepJump &&
                    idx >= m_lastStepStartIdx && idx - m_lastStepStartIdx <= 2) {
                    // 合并相邻 1~2 点内的同一次阶跃跳变，保留更大幅值变化（超过 maxEventsPerChannel 后同样有效）
                    if (absD1 > m_lastStepMaxAbsDelta) {
                        m_lastStepMaxAbsDelta = absD1;
                        if (m_lastStepHasStoredEvent && !m_events.isEmpty()) {
                            m_events.last().prevValue = m_prev1;
                            m_events.last().currValue = v;
                            m_events.last().stepDelta = d1;
                            m_events.last().predictedResidual = e2;
                        }
                    }
                    m_lastAnomalyIdx = idx;
                } else {
                    m_lastStepHasStoredEvent = recordAnomaly(ContinuityAnomalyKind::StepJump, idx, m_prev1, v, d1, e2, 1);
                    m_hasLastAnomaly = true;
                    m_lastAnomalyKind = ContinuityAnomalyKind::StepJump;
                    m_lastAnomalyIdx = idx;
                    m_lastStepStartIdx = idx;
                    m_lastStepMaxAbsDelta = absD1;
                }
            } else if (checkSlope && m_hasPrev2 && absE2 > slopeTh) {
                // 抑制紧跟在跳变后 1~2 点的二阶差分回声
                if (!m_hasLastAnomaly || idx > m_lastAnomalyIdx + 2) {
                    recordAnomaly(ContinuityAnomalyKind::SlopeBreak, idx, m_prev1, v, d1, e2, 1);
                    m_hasLastAnomaly = true;
                    m_lastAnomalyKind = ContinuityAnomalyKind::SlopeBreak;
                    m_lastAnomalyIdx = idx;
                    m_lastStepHasStoredEvent = false;
                }
            }
        }

        m_prev2 = m_prev1;
        m_hasPrev2 = m_hasPrev1;
        m_prev1 = v;
        m_hasPrev1 = true;
    }
    m_hasIntBridge = false;
}

void ContinuityStreamAnalyzer::feedScanChunkInt16(const qint16 *samples, int count,
                                                  quint64 chunkFirstSampleIndex,
                                                  double scale, double offset)
{
    if (!samples || count <= 0) return;
    if (!m_calibrated) finalizeCalibration();

    const double absScale = std::fabs(scale);
    if (absScale <= 1e-18 || !std::isfinite(scale) || !std::isfinite(offset)) {
        QVector<double> fallback(count);
        for (int i = 0; i < count; ++i) fallback[i] = double(samples[i]) * scale + offset;
        feedScanChunk(fallback.constData(), count, chunkFirstSampleIndex);
        return;
    }

    const double stepTh = m_summary.stepThresholdV;
    const double slopeTh = m_summary.slopeThresholdV;
    const bool checkSlope = m_opts.detectSlopeBreak;
    const bool checkFlat = m_opts.detectFlatline;

    // 保守向下取整的整数预筛门限；命中后再用精确 double 判定，确保与 feedScanChunk 100% 等价
    const double stepLimD = stepTh / absScale;
    const qint32 stepThInt = (stepLimD >= 65536.0)
        ? 65536 : qMax<qint32>(0, qint32(std::floor(stepLimD)) - 1);
    const double slopeLimD = slopeTh / absScale;
    const qint32 slopeThInt = (slopeLimD >= 131072.0)
        ? 131072 : qMax<qint32>(0, qint32(std::floor(slopeLimD)) - 1);

    int startIdx = 0;
    if (!m_hasIntBridge && m_hasPrev1) {
        // 如果之前混用过 double 接口，先用前 2 点走双精度衔接桥
        const int bridgeN = qMin(count, 2);
        double tmp[2];
        for (int i = 0; i < bridgeN; ++i) tmp[i] = double(samples[i]) * scale + offset;
        feedScanChunk(tmp, bridgeN, chunkFirstSampleIndex);
        if (bridgeN == 2) {
            m_prev2Raw = samples[0];
            m_prev1Raw = samples[1];
            m_hasIntBridge = true;
            m_flatValRaw = samples[1];
            startIdx = 2;
        } else {
            m_prev1Raw = samples[0];
            m_hasIntBridge = !m_hasPrev2;
            m_flatValRaw = samples[0];
            return;
        }
        if (startIdx >= count) return;
    }

    qint16 chunkMin = samples[startIdx];
    qint16 chunkMax = chunkMin;
    qint32 maxAbsD1Raw = 0;
    qint32 maxAbsE2Raw = 0;

    bool hasP1 = m_hasPrev1;
    bool hasP2 = m_hasPrev2;
    qint32 p1 = m_prev1Raw;
    qint32 p2 = m_prev2Raw;
    quint32 flatRun = m_flatRun;
    qint16 flatRaw = m_flatValRaw;
    quint64 flatStart = m_flatStartIdx;

    const bool useAvx2 = ScopeSimd::hasAvx2();
    const quint32 flatMinRun = quint32(m_opts.flatlineMinRun);

    for (int i = startIdx; i < count; ++i) {
#if SCOPE_SIMD_X86_GCC
        if (useAvx2 && hasP1 && hasP2 && i >= 2 && i + 16 <= count &&
            (!checkFlat || flatRun < flatMinRun) &&
            p1 == qint32(samples[i - 1]) && p2 == qint32(samples[i - 2])) {
            if (ScopeSimd::continuityCheckBlock16_avx2(samples + i, stepThInt, slopeThInt,
                                                       checkSlope, checkFlat,
                                                       chunkMin, chunkMax,
                                                       maxAbsD1Raw, maxAbsE2Raw)) {
                p2 = qint32(samples[i + 14]);
                p1 = qint32(samples[i + 15]);
                if (checkFlat) {
                    flatRaw = samples[i + 15];
                    flatStart = chunkFirstSampleIndex + quint64(i + 15);
                    flatRun = 1;
                }
                i += 15; // loop increments to i + 16
                continue;
            }
        }
#endif
        const qint16 raw = samples[i];
        const qint32 s = qint32(raw);
        const quint64 idx = chunkFirstSampleIndex + quint64(i);

        if (raw < chunkMin) chunkMin = raw;
        if (raw > chunkMax) chunkMax = raw;

        if (checkFlat) {
            if (flatRun == 0) {
                flatRaw = raw;
                flatStart = idx;
                flatRun = 1;
            } else if (raw == flatRaw) {
                ++flatRun;
            } else {
                if (flatRun >= quint32(m_opts.flatlineMinRun)) {
                    m_flatRun = flatRun;
                    m_flatStartIdx = flatStart;
                    m_flatVal = double(flatRaw) * scale + offset;
                    // 更新已扫过的极值以保证 flushFlatlineRun 平台过滤一致
                    const double vLo = qMin(double(chunkMin) * scale + offset, double(chunkMax) * scale + offset);
                    const double vHi = qMax(double(chunkMin) * scale + offset, double(chunkMax) * scale + offset);
                    if (!m_hasMinMax) { m_summary.minV = vLo; m_summary.maxV = vHi; m_hasMinMax = true; }
                    else { if (vLo < m_summary.minV) m_summary.minV = vLo; if (vHi > m_summary.maxV) m_summary.maxV = vHi; }
                    flushFlatlineRun();
                }
                flatRaw = raw;
                flatStart = idx;
                flatRun = 1;
            }
        }

        if (hasP1) {
            const qint32 d1Raw = s - p1;
            const qint32 absD1Raw = d1Raw >= 0 ? d1Raw : -d1Raw;
            if (absD1Raw > maxAbsD1Raw) maxAbsD1Raw = absD1Raw;

            qint32 e2Raw = 0;
            qint32 absE2Raw = 0;
            if (hasP2) {
                e2Raw = s - (2 * p1 - p2);
                absE2Raw = e2Raw >= 0 ? e2Raw : -e2Raw;
                if (absE2Raw > maxAbsE2Raw) maxAbsE2Raw = absE2Raw;
            }

            if (absD1Raw > stepThInt) {
                const double d1 = double(d1Raw) * scale;
                const double absD1 = std::fabs(d1);
                if (absD1 > stepTh) {
                    const double vPrev = double(p1) * scale + offset;
                    const double vCurr = double(s) * scale + offset;
                    const double e2 = hasP2 ? (double(e2Raw) * scale) : 0.0;
                    if (m_hasLastAnomaly && idx <= m_lastAnomalyIdx + 2 &&
                        m_lastAnomalyKind == ContinuityAnomalyKind::StepJump &&
                        idx >= m_lastStepStartIdx && idx - m_lastStepStartIdx <= 2) {
                        if (absD1 > m_lastStepMaxAbsDelta) {
                            m_lastStepMaxAbsDelta = absD1;
                            if (m_lastStepHasStoredEvent && !m_events.isEmpty()) {
                                m_events.last().prevValue = vPrev;
                                m_events.last().currValue = vCurr;
                                m_events.last().stepDelta = d1;
                                m_events.last().predictedResidual = e2;
                            }
                        }
                        m_lastAnomalyIdx = idx;
                    } else {
                        m_lastStepHasStoredEvent = recordAnomaly(
                            ContinuityAnomalyKind::StepJump, idx, vPrev, vCurr, d1, e2, 1);
                        m_hasLastAnomaly = true;
                        m_lastAnomalyKind = ContinuityAnomalyKind::StepJump;
                        m_lastAnomalyIdx = idx;
                        m_lastStepStartIdx = idx;
                        m_lastStepMaxAbsDelta = absD1;
                    }
                } else if (checkSlope && hasP2 && absE2Raw > slopeThInt) {
                    const double e2 = double(e2Raw) * scale;
                    if (std::fabs(e2) > slopeTh && (!m_hasLastAnomaly || idx > m_lastAnomalyIdx + 2)) {
                        const double vPrev = double(p1) * scale + offset;
                        const double vCurr = double(s) * scale + offset;
                        recordAnomaly(ContinuityAnomalyKind::SlopeBreak, idx, vPrev, vCurr, d1, e2, 1);
                        m_hasLastAnomaly = true;
                        m_lastAnomalyKind = ContinuityAnomalyKind::SlopeBreak;
                        m_lastAnomalyIdx = idx;
                        m_lastStepHasStoredEvent = false;
                    }
                }
            } else if (checkSlope && hasP2 && absE2Raw > slopeThInt) {
                const double e2 = double(e2Raw) * scale;
                if (std::fabs(e2) > slopeTh && (!m_hasLastAnomaly || idx > m_lastAnomalyIdx + 2)) {
                    const double vPrev = double(p1) * scale + offset;
                    const double vCurr = double(s) * scale + offset;
                    const double d1 = double(d1Raw) * scale;
                    recordAnomaly(ContinuityAnomalyKind::SlopeBreak, idx, vPrev, vCurr, d1, e2, 1);
                    m_hasLastAnomaly = true;
                    m_lastAnomalyKind = ContinuityAnomalyKind::SlopeBreak;
                    m_lastAnomalyIdx = idx;
                    m_lastStepHasStoredEvent = false;
                }
            }
        }

        p2 = p1;
        hasP2 = hasP1;
        p1 = s;
        hasP1 = true;
    }

    m_summary.totalSamples += quint64(count - startIdx);
    const double vA = double(chunkMin) * scale + offset;
    const double vB = double(chunkMax) * scale + offset;
    const double vLo = qMin(vA, vB);
    const double vHi = qMax(vA, vB);
    if (!m_hasMinMax) {
        m_summary.minV = vLo;
        m_summary.maxV = vHi;
        m_hasMinMax = true;
    } else {
        if (vLo < m_summary.minV) m_summary.minV = vLo;
        if (vHi > m_summary.maxV) m_summary.maxV = vHi;
    }
    const double maxD1V = double(maxAbsD1Raw) * absScale;
    const double maxE2V = double(maxAbsE2Raw) * absScale;
    if (maxD1V > m_summary.maxAbsStepV) m_summary.maxAbsStepV = maxD1V;
    if (maxE2V > m_summary.maxAbsResidualV) m_summary.maxAbsResidualV = maxE2V;

    m_hasPrev1 = hasP1;
    m_hasPrev2 = hasP2;
    m_prev1Raw = p1;
    m_prev2Raw = p2;
    m_prev1 = double(p1) * scale + offset;
    m_prev2 = double(p2) * scale + offset;
    m_hasIntBridge = true;
    m_flatRun = flatRun;
    m_flatValRaw = flatRaw;
    m_flatStartIdx = flatStart;
    if (flatRun > 0) m_flatVal = double(flatRaw) * scale + offset;
}

void ContinuityStreamAnalyzer::finalizeScan()
{
    flushFlatlineRun();
    m_summary.vpp = m_hasMinMax ? qMax(0.0, m_summary.maxV - m_summary.minV) : 0.0;

    quint64 bestGap = 0, bestCnt = 0;
    quint64 wideGap = 0, wideCnt = 0;
    for (auto it = m_spacingHist.cbegin(); it != m_spacingHist.cend(); ++it) {
        const quint64 gap = it.key();
        const quint64 cnt = it.value();
        if (cnt > bestCnt || (cnt == bestCnt && gap > bestGap)) {
            bestCnt = cnt;
            bestGap = gap;
        }
        if (gap >= 32 && (cnt > wideCnt || (cnt == wideCnt && gap > wideGap))) {
            wideCnt = cnt;
            wideGap = gap;
        }
    }
    if (wideCnt > 0 && wideCnt * 2 >= bestCnt) {
        m_summary.dominantSpacingPts = wideGap;
        m_summary.dominantSpacingCount = wideCnt;
    } else {
        m_summary.dominantSpacingPts = bestGap;
        m_summary.dominantSpacingCount = bestCnt;
    }
}
