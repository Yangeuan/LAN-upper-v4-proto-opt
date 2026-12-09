#include "spi_decoder.h"

#include "scope_simd.h"
#include "smb_protocol_engine.h"
#include "voltageconverter.h"

#include <QDateTime>
#include <algorithm>
#include <cmath>
#include <limits>

namespace {

inline void appendHexWord(QString &dst, quint32 val, int bits)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    const int clampedBits = qBound(1, bits, 32);
    const quint32 mask = (clampedBits == 32) ? 0xFFFFFFFFu : ((1u << clampedBits) - 1u);
    const quint32 v = val & mask;
    const int hexWidth = (clampedBits + 3) / 4;
    if (!dst.isEmpty()) dst.append(QLatin1Char(' '));
    QChar buf[8];
    for (int i = hexWidth - 1; i >= 0; --i)
        buf[hexWidth - 1 - i] = QLatin1Char(kHex[(v >> (i * 4)) & 0xFu]);
    dst.append(buf, hexWidth);
}

inline void appendAsciiWord(QString &dst, quint32 val, int bits)
{
    const int clamped = qBound(1, bits, 32);
    if (clamped <= 8) {
        const quint8 b = static_cast<quint8>(val & ((1u << clamped) - 1u));
        dst.append((b >= 0x20 && b <= 0x7E) ? QLatin1Char(char(b)) : QLatin1Char('.'));
        return;
    }
    if ((clamped % 8) == 0) {
        const int byteCount = clamped / 8;
        QChar buf[4];
        for (int i = byteCount - 1; i >= 0; --i) {
            const quint8 b = static_cast<quint8>((val >> (i * 8)) & 0xFFu);
            buf[byteCount - 1 - i] = (b >= 0x20 && b <= 0x7E) ? QLatin1Char(char(b)) : QLatin1Char('.');
        }
        dst.append(buf, byteCount);
        return;
    }
    dst.append(QLatin1Char('.'));
}

struct Int16SchmittThresh {
    bool grounded = false;
    int groundedClass = -1; // 0, 1, or -1 (deadzone)
    bool negScale = false;
    int hiCode = 32768; // v >= vHi
    int loCode = -32769; // v <= vLo
    double scale = 1.0;
    double offset = 0.0;
    double vMid = 0.0;

    void init(const SpiBusStreamDecoder::RawChannelSpec &spec, double threshV, double hystV)
    {
        const double h = qMax(0.0, hystV);
        const double vHi = threshV + h;
        const double vLo = threshV - h;
        vMid = threshV;
        scale = spec.scale;
        offset = spec.offset;
        grounded = spec.grounded || (scale == 0.0) || !std::isfinite(scale);
        if (grounded) {
            const double v0 = spec.grounded ? 0.0 : offset;
            groundedClass = (v0 >= vHi) ? 1 : ((v0 <= vLo) ? 0 : -1);
            negScale = false;
            hiCode = 32768;
            loCode = -32769;
            return;
        }
        negScale = (scale < 0.0);
        if (!negScale) {
            auto rawGe = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d <= -32768.0) return -32768;
                if (d > 32767.0) return 32768;
                int c = int(std::ceil(d));
                while (c > -32768 && double(c - 1) * scale + offset >= vThr) --c;
                while (c <= 32767 && double(c) * scale + offset < vThr) ++c;
                return c;
            };
            auto rawLe = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d >= 32767.0) return 32767;
                if (d < -32768.0) return -32769;
                int c = int(std::floor(d));
                while (c < 32767 && double(c + 1) * scale + offset <= vThr) ++c;
                while (c >= -32768 && double(c) * scale + offset > vThr) --c;
                return c;
            };
            hiCode = rawGe(vHi);
            loCode = rawLe(vLo);
        } else {
            auto rawLeForGeV = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d >= 32767.0) return 32767;
                if (d < -32768.0) return -32769;
                int c = int(std::floor(d));
                while (c < 32767 && double(c + 1) * scale + offset >= vThr) ++c;
                while (c >= -32768 && double(c) * scale + offset < vThr) --c;
                return c;
            };
            auto rawGeForLeV = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d <= -32768.0) return -32768;
                if (d > 32767.0) return 32768;
                int c = int(std::ceil(d));
                while (c > -32768 && double(c - 1) * scale + offset <= vThr) --c;
                while (c <= 32767 && double(c) * scale + offset > vThr) ++c;
                return c;
            };
            hiCode = rawLeForGeV(vHi); // s <= hiCode -> v >= vHi
            loCode = rawGeForLeV(vLo); // s >= loCode -> v <= vLo
        }
    }

    inline double toVoltage(qint16 s) const
    {
        return grounded ? 0.0 : (double(s) * scale + offset);
    }

    inline int classify(qint16 s) const
    {
        if (grounded) return groundedClass;
        if (!negScale)
            return (int(s) >= hiCode) ? 1 : ((int(s) <= loCode) ? 0 : -1);
        return (int(s) <= hiCode) ? 1 : ((int(s) >= loCode) ? 0 : -1);
    }

    // 使用 AVX2 跳过严格满足 targetLogic (0 或 1) 的连续原始样点
    inline int skipWhileStrict(const qint16 *src, int n, int start, int targetLogic) const
    {
        if (grounded) return (groundedClass == targetLogic) ? n : start;
        const bool wantGe = (targetLogic == 1) ? !negScale : negScale;
        const int thr = (targetLogic == 1) ? hiCode : loCode;
        if (wantGe) {
            if (thr <= -32768) return n;
            if (thr > 32767) return start;
            return ScopeSimd::findFirstBelowI16(src, start, n, qint16(thr));
        } else {
            if (thr >= 32767) return n;
            if (thr < -32768) return start;
            return ScopeSimd::findFirstAboveI16(src, start, n, qint16(thr));
        }
    }
};

QString asciiOfWord(quint32 val, int bits)
{
    const int clamped = qBound(1, bits, 32);
    if (clamped <= 8) {
        const quint8 b = static_cast<quint8>(val & ((1u << clamped) - 1u));
        return (b >= 0x20 && b <= 0x7E) ? QString(QChar(b)) : QStringLiteral(".");
    }
    if ((clamped % 8) == 0) {
        const int byteCount = clamped / 8;
        QString out;
        out.reserve(byteCount);
        for (int i = byteCount - 1; i >= 0; --i) {
            const quint8 b = static_cast<quint8>((val >> (i * 8)) & 0xFFu);
            out.append((b >= 0x20 && b <= 0x7E) ? QChar(b) : QLatin1Char('.'));
        }
        return out;
    }
    return QStringLiteral(".");
}

class StreamChannelConditioner
{
public:
    void init(const SpiDecoder::RawChannelInput &in)
    {
        m_gnd = (in.cparams.coupling == CouplingMode::GND);
        m_scale = ScopeDsp::effectiveScale(in.cparams);
        m_off = in.cparams.offsetV;
        m_softAc = (!m_gnd && in.cparams.coupling == CouplingMode::AC && !in.cparams.hardwareAcApplied);
        m_meanCode = 0.0;
        const int effN = in.effectiveCount();
        if (m_softAc && effN > 0) {
            qint16 mn = 0, mx = 0;
            qint64 sum = 0;
            ScopeSimd::minMaxSumI16(in.samples.constData(), effN, mn, mx, sum);
            m_meanCode = double(sum) / double(effN);
        }

        m_bwEnabled = (!m_gnd && effN >= 3 &&
                       in.cparams.bwLimitHz > 0 && in.cparams.sampleRate > 0.0 &&
                       double(in.cparams.bwLimitHz) < in.cparams.sampleRate * 0.48);
        if (m_bwEnabled) {
            constexpr double kPi = 3.14159265358979323846;
            const double k = std::tan(kPi * double(in.cparams.bwLimitHz) / in.cparams.sampleRate);
            const double norm = 1.0 / (1.0 + std::sqrt(2.0) * k + k * k);
            m_b0 = k * k * norm;
            m_b1 = 2.0 * m_b0;
            m_b2 = m_b0;
            m_a1 = 2.0 * (k * k - 1.0) * norm;
            m_a2 = (1.0 - std::sqrt(2.0) * k + k * k) * norm;
        }
        m_baseSet = false;
        m_base = 0.0;
        m_x1 = m_x2 = m_y1 = m_y2 = 0.0;
    }

    void convertChunk(const qint16 *src, int n, QVector<double> &dst)
    {
        dst.resize(n);
        if (n <= 0 || !src)
            return;
        if (m_gnd) {
            std::fill(dst.begin(), dst.end(), 0.0);
            return;
        }
        double *out = dst.data();
        if (!m_bwEnabled) {
            const double off = m_softAc ? (-m_meanCode * m_scale) : m_off;
            ScopeSimd::convertI16ToDouble(src, out, n, m_scale, off);
            return;
        }

        for (int i = 0; i < n; ++i) {
            const double v = m_softAc
                ? ((double(src[i]) - m_meanCode) * m_scale)
                : (double(src[i]) * m_scale + m_off);
            if (!m_baseSet) {
                m_base = v;
                m_baseSet = true;
            }
            const double x0 = v - m_base;
            const double y0 = m_b0 * x0 + m_b1 * m_x1 + m_b2 * m_x2 - m_a1 * m_y1 - m_a2 * m_y2;
            m_x2 = m_x1;
            m_x1 = x0;
            m_y2 = m_y1;
            m_y1 = y0;
            out[i] = m_base + y0;
        }
    }

private:
    bool m_gnd = false;
    bool m_softAc = false;
    bool m_bwEnabled = false;
    bool m_baseSet = false;
    double m_scale = 1.0;
    double m_off = 0.0;
    double m_meanCode = 0.0;
    double m_b0 = 0.0, m_b1 = 0.0, m_b2 = 0.0, m_a1 = 0.0, m_a2 = 0.0;
    double m_base = 0.0, m_x1 = 0.0, m_x2 = 0.0, m_y1 = 0.0, m_y2 = 0.0;
};

} // namespace

quint32 SpiDecoderConfig::requiredChannelMask() const
{
    quint32 mask = 0;
    if (sclkCh >= 0 && sclkCh < 32) mask |= (1u << sclkCh);
    if (hasMosi()) mask |= (1u << mosiCh);
    if (hasMiso()) mask |= (1u << misoCh);
    if (hasCs())   mask |= (1u << csCh);
    return mask;
}

QString SpiDecodedWord::formatMosi(SerialDisplayRadix radix, int configuredWordBits) const
{
    if (!hasMosi)
        return QStringLiteral("-");
    const int bits = (bitCount > 0) ? bitCount : qBound(4, configuredWordBits, 32);
    return SpiDecoder::formatValue(mosiValue, radix, bits);
}

QString SpiDecodedWord::formatMiso(SerialDisplayRadix radix, int configuredWordBits) const
{
    if (!hasMiso)
        return QStringLiteral("-");
    const int bits = (bitCount > 0) ? bitCount : qBound(4, configuredWordBits, 32);
    return SpiDecoder::formatValue(misoValue, radix, bits);
}

QString SpiDecodedWord::asciiPairText(int configuredWordBits) const
{
    const int bits = (bitCount > 0) ? bitCount : qBound(4, configuredWordBits, 32);
    if (hasMosi && hasMiso)
        return QStringLiteral("%1 | %2").arg(asciiOfWord(mosiValue, bits), asciiOfWord(misoValue, bits));
    if (hasMosi)
        return asciiOfWord(mosiValue, bits);
    if (hasMiso)
        return asciiOfWord(misoValue, bits);
    return QStringLiteral("-");
}

QString SpiDecodedWord::statusText() const
{
    if (incompleteWord && clkGlitchWarning)
        return QStringLiteral("残缺字(%1位)+毛刺").arg(bitCount);
    if (incompleteWord)
        return QStringLiteral("残缺字(%1位)").arg(bitCount);
    if (clkGlitchWarning)
        return QStringLiteral("时钟毛刺");
    return QStringLiteral("正常");
}

int SpiDecodeResult::totalErrorWords() const
{
    if (store)
        return int(qMin<quint64>(store->errorWordCount(), quint64(std::numeric_limits<int>::max())));
    int count = 0;
    for (const auto &w : words) {
        if (w.hasError())
            ++count;
    }
    return count;
}

SpiDecodedWord SpiDecodeResult::wordAt(quint64 idx) const
{
    SpiDecodedWord out;
    if (store) {
        CompactSpiWord cw{};
        if (store->readWord(idx, cw)) {
            out.transactionId = int(cw.transactionId);
            out.startSample = cw.startSample;
            out.endSample = cw.endSample();
            out.startTimeMs = store->sampleToMs(cw.startSample);
            out.endTimeMs = store->sampleToMs(cw.endSample());
            out.hasMosi = cw.hasMosi();
            out.mosiValue = cw.mosiValue;
            out.hasMiso = cw.hasMiso();
            out.misoValue = cw.misoValue;
            out.bitCount = int(cw.bitCount);
            out.incompleteWord = cw.incompleteWord();
            out.clkGlitchWarning = cw.clkGlitchWarning();
        }
        return out;
    }
    if (idx < quint64(words.size()))
        return words.at(int(idx));
    return out;
}

SpiDecodedTransaction SpiDecodeResult::transactionHeaderAt(quint64 idx) const
{
    SpiDecodedTransaction out;
    if (store) {
        CompactSpiTransaction ctx{};
        if (store->readTransaction(idx, ctx)) {
            out.transactionId = int(idx);
            out.startSample = ctx.startSample;
            out.endSample = ctx.endSample;
            out.startTimeMs = store->sampleToMs(ctx.startSample);
            out.endTimeMs = store->sampleToMs(ctx.endSample);
            out.firstWordIdx = int(qMin<quint64>(ctx.firstWordIdx, quint64(std::numeric_limits<int>::max())));
            out.wordCount = int(ctx.wordCount);
            out.errorCount = int(ctx.errorCount);
            out.statusText = (ctx.errorCount == 0)
                ? QStringLiteral("正常")
                : QStringLiteral("%1 处错误").arg(ctx.errorCount);
        }
        return out;
    }
    if (idx < quint64(transactions.size()))
        return transactions.at(int(idx));
    return out;
}

QString SpiDecodeResult::formatTxData(quint64 idx, bool isMosi, SerialDisplayRadix radix,
                                      int wordBits, int maxWords) const
{
    if (store) {
        if (radix == SerialDisplayRadix::Hex)
            return store->formatTxHex(idx, isMosi, maxWords);
        CompactSpiTransaction ctx{};
        if (!store->readTransaction(idx, ctx) || ctx.wordCount == 0)
            return QString();
        const quint64 limit = (maxWords > 0) ? std::min<quint64>(ctx.wordCount, quint64(maxWords))
                                             : quint64(ctx.wordCount);
        std::vector<CompactSpiWord> buf(static_cast<size_t>(limit));
        const quint64 got = store->readWords(ctx.firstWordIdx, limit, buf.data());
        QStringList parts;
        parts.reserve(int(got));
        for (quint64 i = 0; i < got; ++i) {
            const auto &w = buf[size_t(i)];
            const int bits = (w.bitCount > 0) ? int(w.bitCount) : wordBits;
            parts.append(SpiDecoder::formatValue(isMosi ? w.mosiValue : w.misoValue, radix, bits));
        }
        QString joined = parts.join(QLatin1Char(' '));
        if (ctx.wordCount > got)
            joined += QStringLiteral(" ...(+%1)").arg(ctx.wordCount - got);
        return joined;
    }
    if (idx >= quint64(transactions.size()))
        return {};
    const auto &tx = transactions.at(int(idx));
    if (radix == SerialDisplayRadix::Hex)
        return isMosi ? tx.mosiHexText : tx.misoHexText;
    const int first = qMax(0, tx.firstWordIdx);
    const int limit = (maxWords > 0) ? qMin(tx.wordCount, maxWords) : tx.wordCount;
    const int end = qMin(words.size(), first + limit);
    QStringList parts;
    parts.reserve(qMax(0, end - first));
    for (int i = first; i < end; ++i) {
        const auto &w = words.at(i);
        parts.append(isMosi ? w.formatMosi(radix, wordBits) : w.formatMiso(radix, wordBits));
    }
    QString joined = parts.join(QLatin1Char(' '));
    if (tx.wordCount > limit)
        joined += QStringLiteral(" ...");
    return joined;
}

QString SpiDecodeResult::formatTxAscii(quint64 idx, bool hasMosi, bool hasMiso,
                                       int /*wordBits*/, int maxWords) const
{
    if (store) {
        if (hasMosi && hasMiso)
            return QStringLiteral("%1 | %2").arg(store->formatTxAscii(idx, true, maxWords),
                                                 store->formatTxAscii(idx, false, maxWords));
        if (hasMosi) return store->formatTxAscii(idx, true, maxWords);
        if (hasMiso) return store->formatTxAscii(idx, false, maxWords);
        return {};
    }
    if (idx >= quint64(transactions.size())) return {};
    const auto &tx = transactions.at(int(idx));
    if (hasMosi && hasMiso) return QStringLiteral("%1 | %2").arg(tx.mosiAsciiText, tx.misoAsciiText);
    if (hasMosi) return tx.mosiAsciiText;
    if (hasMiso) return tx.misoAsciiText;
    return {};
}

void SpiBusStreamDecoder::MatchedChannelFilter::init(double threshV, double hystV, int defaultIdle)
{
    const double h = qMax(0.0, hystV);
    vHi = threshV + h;
    vLo = threshV - h;
    initialized = false;
    schmittState = (defaultIdle != 0) ? 1 : 0;
    hist[0] = schmittState;
    hist[1] = schmittState;
    histSample[0] = 0;
    histSample[1] = 0;
    histCount = 0;
    glitchDetected = false;
}

bool SpiBusStreamDecoder::MatchedChannelFilter::push(
    double v, quint64 globalIdx, int &outLogic, quint64 &outSampleIdx, bool &outGlitch)
{
    if (!initialized) {
        initialized = true;
        const double mid = 0.5 * (vHi + vLo);
        if (v >= vHi)
            schmittState = 1;
        else if (v <= vLo)
            schmittState = 0;
        else
            schmittState = (v >= mid) ? 1 : 0;
    } else {
        if (v >= vHi)
            schmittState = 1;
        else if (v <= vLo)
            schmittState = 0;
    }
    const int cur = schmittState;

    if (histCount == 0) {
        hist[0] = cur;
        histSample[0] = globalIdx;
        histCount = 1;
        return false;
    }

    if (histCount == 1) {
        outLogic = hist[0];
        outSampleIdx = histSample[0];
        outGlitch = false;
        hist[1] = cur;
        histSample[1] = globalIdx;
        histCount = 2;
        return true;
    }

    int middle = hist[1];
    outGlitch = (hist[0] == cur && hist[1] != hist[0]);
    if (outGlitch) {
        middle = hist[0];
        glitchDetected = true;
    }
    outLogic = middle;
    outSampleIdx = histSample[1];

    hist[0] = middle;
    histSample[0] = histSample[1];
    hist[1] = cur;
    histSample[1] = globalIdx;
    return true;
}

bool SpiBusStreamDecoder::MatchedChannelFilter::flushLast(int &outLogic, quint64 &outSampleIdx)
{
    if (histCount == 0)
        return false;
    if (histCount == 1) {
        outLogic = hist[0];
        outSampleIdx = histSample[0];
        histCount = 0;
        return true;
    }
    outLogic = hist[1];
    outSampleIdx = histSample[1];
    histCount = 0;
    return true;
}

void SpiBusStreamDecoder::begin(const SpiDecoderConfig &cfg, double sampleRate, double baseTimeMs)
{
    m_cfg = cfg;
    m_cfg.cpol = cfg.cpol & 1;
    m_cfg.cpha = cfg.cpha & 1;
    m_cfg.wordBits = qBound(4, cfg.wordBits, 32);
    m_cfg.hysteresisV = qMax(0.0, cfg.hysteresisV);
    m_cfg.idleTimeoutUs = qMax(0.01, cfg.idleTimeoutUs);

    m_sampleRate = (sampleRate > 0.0) ? sampleRate : 1000000.0;
    m_baseTimeMs = baseTimeMs;
    m_idleTimeoutSamples = quint64(qMax<qint64>(1, qRound64(m_cfg.idleTimeoutUs * 1e-6 * m_sampleRate)));

    m_sclkFilter.init(m_cfg.effectiveSclkThresh(), m_cfg.hysteresisV, m_cfg.cpol);
    m_mosiFilter.init(m_cfg.effectiveMosiThresh(), m_cfg.hysteresisV, 0);
    m_misoFilter.init(m_cfg.effectiveMisoThresh(), m_cfg.hysteresisV, 0);
    m_csFilter.init(m_cfg.effectiveCsThresh(), m_cfg.hysteresisV, m_cfg.csActiveLow ? 1 : 0);

    m_hasPrevSample = false;
    m_prevSclk = m_cfg.cpol;
    m_prevCs = m_cfg.csActiveLow ? 1 : 0;
    m_lastProcessedSample = 0;

    m_inTransaction = false;
    m_nextTransactionId = 0;
    m_activeTxIndex = -1;
    m_lastSampleEdgeIdx = 0;
    m_hasSampleEdgeInTx = false;

    m_bitAccCount = 0;
    m_mosiShift = 0;
    m_misoShift = 0;
    m_wordStartSample = 0;
    m_wordLastEdgeSample = 0;
    m_wordGlitchFlag = false;

    m_prevRisingSample = 0;
    m_hasPrevRising = false;
    m_prevFallingSample = 0;
    m_hasPrevFalling = false;
    m_halfPeriodSamples.clear();
    m_maxWordDurationMs = 0.0;

    m_words.clear();
    m_transactions.clear();
    m_compactMode = false;
    m_compactWordSink = nullptr;
    m_compactTxSink = nullptr;
    m_compactWordBatch.clear();
    m_compactTxBatch.clear();
    m_activeCompactTx = {};
    m_hasActiveCompactLastWord = false;
    m_activeCompactLastWord = {};
    m_emittedWords = 0;
    m_emittedTxs = 0;
    m_globalWordCursor = 0;
}

void SpiBusStreamDecoder::setCompactSinks(CompactWordSink wordSink, CompactTxSink txSink,
                                          quint64 initialGlobalWordIdx, quint32 initialTxId)
{
    m_compactMode = (wordSink != nullptr || txSink != nullptr);
    m_compactWordSink = std::move(wordSink);
    m_compactTxSink = std::move(txSink);
    m_compactWordBatch.clear();
    m_compactTxBatch.clear();
    if (m_compactMode) {
        m_compactWordBatch.reserve(4096);
        m_compactTxBatch.reserve(1024);
    }
    m_globalWordCursor = initialGlobalWordIdx;
    m_nextTransactionId = int(initialTxId);
    m_hasActiveCompactLastWord = false;
    m_emittedWords = 0;
    m_emittedTxs = 0;
}

void SpiBusStreamDecoder::flushCompactBatches()
{
    if (!m_compactMode) return;
    if (m_compactWordSink && !m_compactWordBatch.empty()) {
        m_compactWordSink(m_compactWordBatch.data(), m_compactWordBatch.size());
        m_compactWordBatch.clear();
    }
    if (m_compactTxSink && !m_compactTxBatch.empty()) {
        m_compactTxSink(m_compactTxBatch.data(), m_compactTxBatch.size());
        m_compactTxBatch.clear();
    }
}

void SpiBusStreamDecoder::skipStrictIdleGap(quint64 nextGlobalSample, int steadySclkLogic, int steadyCsLogic)
{
    if (m_inTransaction)
        closeActiveTransaction((!m_cfg.hasCs() && m_hasSampleEdgeInTx)
                                   ? (m_lastSampleEdgeIdx + 1ULL)
                                   : (m_lastProcessedSample + 1ULL));
    if (nextGlobalSample < 2ULL) return;
    const quint64 s0 = nextGlobalSample - 2ULL;
    const quint64 s1 = nextGlobalSample - 1ULL;
    auto resetFilter = [s0, s1](MatchedChannelFilter &f, int logic) {
        f.initialized = true;
        f.schmittState = logic;
        f.hist[0] = logic;
        f.hist[1] = logic;
        f.histSample[0] = s0;
        f.histSample[1] = s1;
        f.histCount = 2;
        f.glitchDetected = false;
    };
    resetFilter(m_sclkFilter, steadySclkLogic);
    resetFilter(m_mosiFilter, 0);
    resetFilter(m_misoFilter, 0);
    resetFilter(m_csFilter, steadyCsLogic);
    m_hasPrevSample = true;
    m_prevSclk = steadySclkLogic;
    m_prevCs = steadyCsLogic;
    m_lastProcessedSample = s0;
}

void SpiBusStreamDecoder::feed(const double *sclk,
                               const double *mosi,
                               const double *miso,
                               const double *cs,
                               int count,
                               quint64 firstGlobalSample,
                               const std::atomic_bool *cancel)
{
    if (!sclk || count <= 0)
        return;

    const int defaultCs = m_cfg.csActiveLow ? 1 : 0;
    const bool useMosi = m_cfg.hasMosi() && (mosi != nullptr);
    const bool useMiso = m_cfg.hasMiso() && (miso != nullptr);
    const bool useCs = m_cfg.hasCs() && (cs != nullptr);

    for (int i = 0; i < count; ++i) {
        if ((i & 0xFFFF) == 0 && cancel && cancel->load(std::memory_order_relaxed))
            return;
        const quint64 idx = firstGlobalSample + quint64(i);
        int sclkLogic = 0;
        quint64 outIdx = 0;
        bool sclkGlitch = false;
        const bool sclkReady = m_sclkFilter.push(sclk[i], idx, sclkLogic, outIdx, sclkGlitch);

        int mosiLogic = 0;
        if (useMosi) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            m_mosiFilter.push(mosi[i], idx, mosiLogic, dummyIdx, dummyGlitch);
        }

        int misoLogic = 0;
        if (useMiso) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            m_misoFilter.push(miso[i], idx, misoLogic, dummyIdx, dummyGlitch);
        }

        int csLogic = defaultCs;
        if (useCs) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            m_csFilter.push(cs[i], idx, csLogic, dummyIdx, dummyGlitch);
        }

        if (sclkReady)
            processAlignedSample(outIdx, sclkLogic, mosiLogic, misoLogic, csLogic, sclkGlitch);
    }
}

void SpiBusStreamDecoder::feedRawI16(const qint16 *rawSclk, const RawChannelSpec &sclkSpec,
                                     const qint16 *rawMosi, const RawChannelSpec &mosiSpec,
                                     const qint16 *rawMiso, const RawChannelSpec &misoSpec,
                                     const qint16 *rawCs, const RawChannelSpec &csSpec,
                                     int count, quint64 firstGlobalSample,
                                     const std::atomic_bool *cancel)
{
    if (!rawSclk || count <= 0)
        return;

    const int defaultCs = m_cfg.csActiveLow ? 1 : 0;
    const bool useMosi = m_cfg.hasMosi() && (rawMosi != nullptr);
    const bool useMiso = m_cfg.hasMiso() && (rawMiso != nullptr);
    const bool useCs = m_cfg.hasCs() && (rawCs != nullptr);

    Int16SchmittThresh sclkThr, mosiThr, misoThr, csThr;
    sclkThr.init(sclkSpec, m_cfg.effectiveSclkThresh(), m_cfg.hysteresisV);
    if (useMosi) mosiThr.init(mosiSpec, m_cfg.effectiveMosiThresh(), m_cfg.hysteresisV);
    if (useMiso) misoThr.init(misoSpec, m_cfg.effectiveMisoThresh(), m_cfg.hysteresisV);
    if (useCs)   csThr.init(csSpec, m_cfg.effectiveCsThresh(), m_cfg.hysteresisV);

    auto pushRawFull = [&](int i) {
        const quint64 idx = firstGlobalSample + quint64(i);
        int sclkLogic = 0;
        quint64 outIdx = 0;
        bool sclkGlitch = false;
        const bool sclkReady = m_sclkFilter.push(sclkThr.toVoltage(rawSclk[i]), idx, sclkLogic, outIdx, sclkGlitch);

        int mosiLogic = 0;
        if (useMosi) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            m_mosiFilter.push(mosiThr.toVoltage(rawMosi[i]), idx, mosiLogic, dummyIdx, dummyGlitch);
        }
        int misoLogic = 0;
        if (useMiso) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            m_misoFilter.push(misoThr.toVoltage(rawMiso[i]), idx, misoLogic, dummyIdx, dummyGlitch);
        }
        int csLogic = defaultCs;
        if (useCs) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            m_csFilter.push(csThr.toVoltage(rawCs[i]), idx, csLogic, dummyIdx, dummyGlitch);
        }
        if (sclkReady)
            processAlignedSample(outIdx, sclkLogic, mosiLogic, misoLogic, csLogic, sclkGlitch);
    };

    if (count < 16) {
        for (int i = 0; i < count; ++i) pushRawFull(i);
        return;
    }

    // 单步整数推入匹配滤波器（零浮点，与 MatchedChannelFilter::push 100% 比特等价）
    auto pushFilterI16 = [](MatchedChannelFilter &f, const Int16SchmittThresh &thr,
                            qint16 s, quint64 globalIdx,
                            int &outLogic, quint64 &outSampleIdx, bool &outGlitch) {
        const int cls = thr.classify(s);
        if (cls >= 0) f.schmittState = cls;
        const int cur = f.schmittState;
        int middle = f.hist[1];
        outGlitch = (f.hist[0] == cur && f.hist[1] != f.hist[0]);
        if (outGlitch) {
            middle = f.hist[0];
            f.glitchDetected = true;
        }
        outLogic = middle;
        outSampleIdx = f.histSample[1];
        f.hist[0] = middle;
        f.histSample[0] = f.histSample[1];
        f.hist[1] = cur;
        f.histSample[1] = globalIdx;
    };

    // 头部 4 点走完整推入，确保 histCount == 2 且 m_hasPrevSample == true
    for (int i = 0; i < 4; ++i) pushRawFull(i);

    // 严格 O(N) 单调前进懒同步状态（根除浮空/死区引脚 O(N^2) 灾难！）
    struct MonotoneLazySync {
        MatchedChannelFilter filter;
        int syncedPos = 3; // 已精确推进到的局部下标（含）

        int advanceTo(const qint16 *raw, const Int16SchmittThresh &thr,
                      quint64 firstGlobal, int targetIncl,
                      const decltype(pushFilterI16) &pushFn)
        {
            if (targetIncl <= syncedPos)
                return filter.hist[0];
            // 仅向回搜索至 syncedPos + 1（绝不越过已推进位置，保证全局 O(N)）
            int anchor = -1;
            int anchorVal = 0;
            const int minSearch = qMax(1, syncedPos + 1);
            for (int k = targetIncl - 1; k >= minSearch; --k) {
                const int c1 = thr.classify(raw[k]);
                if (c1 >= 0 && thr.classify(raw[k - 1]) == c1) {
                    anchor = k;
                    anchorVal = c1;
                    break;
                }
            }
            int lastOut = filter.hist[0];
            int kStart = syncedPos + 1;
            if (anchor >= minSearch) {
                filter.initialized = true;
                filter.schmittState = anchorVal;
                filter.hist[0] = anchorVal;
                filter.hist[1] = anchorVal;
                filter.histSample[0] = firstGlobal + quint64(anchor - 1);
                filter.histSample[1] = firstGlobal + quint64(anchor);
                filter.histCount = 2;
                lastOut = anchorVal;
                kStart = anchor + 1;
            }
            for (int k = kStart; k <= targetIncl; ++k) {
                quint64 dummyIdx = 0;
                bool dummyGlitch = false;
                pushFn(filter, thr, raw[k], firstGlobal + quint64(k), lastOut, dummyIdx, dummyGlitch);
            }
            syncedPos = targetIncl;
            return lastOut;
        }
    };

    MonotoneLazySync mosiLazy{m_mosiFilter, 3};
    MonotoneLazySync misoLazy{m_misoFilter, 3};

    // SCLK 跳扫后向前回溯同步（仅向回扫描到 prevSynced + 1，严格 O(N)）
    auto resyncSclkForward = [&](int fromSynced, int targetIncl, int &outPrevLogic) {
        int anchor = -1;
        int anchorVal = 0;
        const int minSearch = qMax(1, fromSynced + 1);
        for (int k = targetIncl - 1; k >= minSearch; --k) {
            const int c1 = sclkThr.classify(rawSclk[k]);
            if (c1 >= 0 && sclkThr.classify(rawSclk[k - 1]) == c1) {
                anchor = k;
                anchorVal = c1;
                break;
            }
        }
        int lastOut = m_prevSclk;
        int kStart = fromSynced + 1;
        if (anchor >= minSearch) {
            m_sclkFilter.initialized = true;
            m_sclkFilter.schmittState = anchorVal;
            m_sclkFilter.hist[0] = anchorVal;
            m_sclkFilter.hist[1] = anchorVal;
            m_sclkFilter.histSample[0] = firstGlobalSample + quint64(anchor - 1);
            m_sclkFilter.histSample[1] = firstGlobalSample + quint64(anchor);
            m_sclkFilter.histCount = 2;
            lastOut = anchorVal;
            kStart = anchor + 1;
        }
        for (int k = kStart; k <= targetIncl; ++k) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            pushFilterI16(m_sclkFilter, sclkThr, rawSclk[k], firstGlobalSample + quint64(k),
                          lastOut, dummyIdx, dummyGlitch);
        }
        outPrevLogic = lastOut;
    };

    auto evalMatchedAt = [&](const qint16 *raw, const Int16SchmittThresh &thr,
                             MonotoneLazySync &lazy, int t) -> int {
        const int cm2 = thr.classify(raw[t - 2]);
        const int cm1 = thr.classify(raw[t - 1]);
        const int c0  = thr.classify(raw[t]);
        const int cp1 = thr.classify(raw[t + 1]);
        if (cm2 >= 0 && cm1 >= 0 && c0 >= 0 && cp1 >= 0 && cm2 == cm1)
            return (cm1 == cp1) ? cm1 : c0;
        return lazy.advanceTo(raw, thr, firstGlobalSample, t + 1, pushFilterI16);
    };

    // 双通道联合 AVX2/SSE2 跳扫（CS 激活期内同时跳过 SCLK/CS 双恒定区间！）
    auto skipWhileBothStrict = [&](int start, int limit, int wantSclk, int wantCs) -> int {
        if (sclkThr.grounded || csThr.grounded) {
            if (sclkThr.grounded && sclkThr.groundedClass != wantSclk) return start;
            if (csThr.grounded && csThr.groundedClass != wantCs) return start;
            if (sclkThr.grounded && csThr.grounded) return limit;
            if (sclkThr.grounded) return csThr.skipWhileStrict(rawCs, limit, start, wantCs);
            return sclkThr.skipWhileStrict(rawSclk, limit, start, wantSclk);
        }
        const bool sWantGe = (wantSclk == 1) ? !sclkThr.negScale : sclkThr.negScale;
        const int  sThrInt = (wantSclk == 1) ? sclkThr.hiCode : sclkThr.loCode;
        const bool cWantGe = (wantCs == 1)   ? !csThr.negScale : csThr.negScale;
        const int  cThrInt = (wantCs == 1)   ? csThr.hiCode : csThr.loCode;
        if ((sWantGe && sThrInt > 32767) || (!sWantGe && sThrInt < -32768) ||
            (cWantGe && cThrInt > 32767) || (!cWantGe && cThrInt < -32768))
            return start;
        const bool sAlwaysOk = (sWantGe && sThrInt <= -32768) || (!sWantGe && sThrInt >= 32767);
        const bool cAlwaysOk = (cWantGe && cThrInt <= -32768) || (!cWantGe && cThrInt >= 32767);
        if (sAlwaysOk && cAlwaysOk) return limit;
        if (sAlwaysOk) return csThr.skipWhileStrict(rawCs, limit, start, wantCs);
        if (cAlwaysOk) return sclkThr.skipWhileStrict(rawSclk, limit, start, wantSclk);
        return ScopeSimd::findFirstSpiChangeI16(
            rawSclk, rawCs, start, limit,
            sWantGe, qint16(sThrInt),
            cWantGe, qint16(cThrInt));
    };

    const int csIdle = defaultCs;
    const int activeLevel = m_cfg.csActiveLow ? 0 : 1;
    const bool sampleOnRising = (m_cfg.cpol == m_cfg.cpha);
    const int interiorEnd = count - 2;

    int i = 4;
    int cancelCheckAt = 65536;
    while (i < interiorEnd) {
        if (i >= cancelCheckAt) {
            if (cancel && cancel->load(std::memory_order_relaxed))
                return;
            cancelCheckAt = i + 65536;
        }

        // 1) CS 空闲期 32-wide AVX2 / 8-wide SSE2 跳扫
        if (useCs && !m_inTransaction &&
            m_csFilter.hist[0] == csIdle && m_csFilter.hist[1] == csIdle && m_csFilter.schmittState == csIdle) {
            const int nextIdx = csThr.skipWhileStrict(rawCs, interiorEnd, i, csIdle);
            if (nextIdx > i + 2) {
                const int syncAt = nextIdx - 1;
                m_csFilter.schmittState = csIdle;
                m_csFilter.hist[0] = csIdle;
                m_csFilter.hist[1] = csIdle;
                m_csFilter.histSample[0] = firstGlobalSample + quint64(syncAt - 1);
                m_csFilter.histSample[1] = firstGlobalSample + quint64(syncAt);
                m_prevCs = csIdle;
                m_lastProcessedSample = firstGlobalSample + quint64(syncAt - 1);
                resyncSclkForward(i - 1, syncAt, m_prevSclk);
                i = nextIdx;
                if (i >= interiorEnd) break;
            }
        } else if (useCs && m_inTransaction &&
                   m_csFilter.hist[0] == activeLevel && m_csFilter.hist[1] == activeLevel && m_csFilter.schmittState == activeLevel &&
                   m_sclkFilter.hist[0] == m_sclkFilter.hist[1] && m_sclkFilter.hist[1] == m_sclkFilter.schmittState) {
            // 2) CS 激活期内双通道联合 AVX2/SSE2 跳扫（同时掠过 SCLK 与 CS 均未跳变的样点！）
            const int curSclk = m_sclkFilter.schmittState;
            const int nextIdx = skipWhileBothStrict(i, interiorEnd, curSclk, activeLevel);
            if (nextIdx > i + 2) {
                const int syncAt = nextIdx - 1;
                m_csFilter.schmittState = activeLevel;
                m_csFilter.hist[0] = activeLevel;
                m_csFilter.hist[1] = activeLevel;
                m_csFilter.histSample[0] = firstGlobalSample + quint64(syncAt - 1);
                m_csFilter.histSample[1] = firstGlobalSample + quint64(syncAt);
                m_prevCs = activeLevel;
                m_sclkFilter.schmittState = curSclk;
                m_sclkFilter.hist[0] = curSclk;
                m_sclkFilter.hist[1] = curSclk;
                m_sclkFilter.histSample[0] = firstGlobalSample + quint64(syncAt - 1);
                m_sclkFilter.histSample[1] = firstGlobalSample + quint64(syncAt);
                m_prevSclk = curSclk;
                m_lastProcessedSample = firstGlobalSample + quint64(syncAt - 1);
                i = nextIdx;
                if (i >= interiorEnd) break;
            }
        } else if (!useCs &&
                   m_sclkFilter.hist[0] == m_sclkFilter.hist[1] &&
                   m_sclkFilter.hist[1] == m_sclkFilter.schmittState) {
            // 3) 无 CS 模式下的恒定 SCLK 空闲区 32-wide AVX2/SSE2 跳扫
            const int curSclk = m_sclkFilter.schmittState;
            const int nextIdx = sclkThr.skipWhileStrict(rawSclk, interiorEnd, i, curSclk);
            if (nextIdx > i + 2) {
                const int syncAt = nextIdx - 1;
                m_sclkFilter.schmittState = curSclk;
                m_sclkFilter.hist[0] = curSclk;
                m_sclkFilter.hist[1] = curSclk;
                m_sclkFilter.histSample[0] = firstGlobalSample + quint64(syncAt - 1);
                m_sclkFilter.histSample[1] = firstGlobalSample + quint64(syncAt);
                m_prevSclk = curSclk;
                m_lastProcessedSample = firstGlobalSample + quint64(syncAt - 1);
                i = nextIdx;
                if (i >= interiorEnd) break;
            }
        }

        // 4) 仅推进 SCLK 与 CS（完全不访问 MOSI/MISO 内存）
        const quint64 gIdx = firstGlobalSample + quint64(i);
        int sclkLogic = 0;
        quint64 outIdx = 0;
        bool sclkGlitch = false;
        pushFilterI16(m_sclkFilter, sclkThr, rawSclk[i], gIdx, sclkLogic, outIdx, sclkGlitch);

        int csLogic = defaultCs;
        if (useCs) {
            quint64 dummyIdx = 0;
            bool dummyGlitch = false;
            pushFilterI16(m_csFilter, csThr, rawCs[i], gIdx, csLogic, dummyIdx, dummyGlitch);
        }

        const bool sclkChanged = (sclkLogic != m_prevSclk);
        const bool csChanged = useCs && (csLogic != m_prevCs);
        if (!sclkChanged && !csChanged) {
            m_lastProcessedSample = outIdx;
            ++i;
            continue;
        }

        const bool isSampleEdge = sampleOnRising ? (m_prevSclk == 0 && sclkLogic == 1)
                                                 : (m_prevSclk == 1 && sclkLogic == 0);
        const bool willBeInTx = useCs ? (csLogic == activeLevel) : (m_inTransaction || isSampleEdge);

        int mosiLogic = 0;
        int misoLogic = 0;
        if (isSampleEdge && willBeInTx) {
            const int t = i - 1;
            if (useMosi) mosiLogic = evalMatchedAt(rawMosi, mosiThr, mosiLazy, t);
            if (useMiso) misoLogic = evalMatchedAt(rawMiso, misoThr, misoLazy, t);
        }
        processAlignedSample(outIdx, sclkLogic, mosiLogic, misoLogic, csLogic, sclkGlitch);
        ++i;
    }

    // 块尾重新对齐 MOSI/MISO 滤波器并完整推入最后 2 点（严格 O(N)），确保跨块与 finish() 100% 比特精确
    if (useMosi) {
        mosiLazy.advanceTo(rawMosi, mosiThr, firstGlobalSample, interiorEnd - 1, pushFilterI16);
        m_mosiFilter = mosiLazy.filter;
    }
    if (useMiso) {
        misoLazy.advanceTo(rawMiso, misoThr, firstGlobalSample, interiorEnd - 1, pushFilterI16);
        m_misoFilter = misoLazy.filter;
    }
    for (int k = interiorEnd; k < count; ++k) pushRawFull(k);
}

void SpiBusStreamDecoder::finish()
{
    int sclkLogic = 0;
    quint64 outIdx = 0;
    if (m_sclkFilter.flushLast(sclkLogic, outIdx)) {
        int mosiLogic = 0;
        quint64 dummyIdx = 0;
        if (m_cfg.hasMosi())
            m_mosiFilter.flushLast(mosiLogic, dummyIdx);

        int misoLogic = 0;
        if (m_cfg.hasMiso())
            m_misoFilter.flushLast(misoLogic, dummyIdx);

        int csLogic = m_cfg.csActiveLow ? 1 : 0;
        if (m_cfg.hasCs())
            m_csFilter.flushLast(csLogic, dummyIdx);

        processAlignedSample(outIdx, sclkLogic, mosiLogic, misoLogic, csLogic, false);
    }

    if (m_inTransaction)
        closeActiveTransaction(m_lastProcessedSample + 1ULL);
    flushCompactBatches();
}

double SpiBusStreamDecoder::sampleToMs(quint64 sampleIdx) const
{
    return m_baseTimeMs + double(sampleIdx) * 1000.0 / m_sampleRate;
}

void SpiBusStreamDecoder::startNewTransaction(quint64 startSample)
{
    if (m_inTransaction)
        closeActiveTransaction(startSample);

    if (m_compactMode) {
        m_activeCompactTx = {};
        m_activeCompactTx.startSample = startSample;
        m_activeCompactTx.endSample = startSample + 1ULL;
        m_activeCompactTx.firstWordIdx = m_globalWordCursor;
        m_activeCompactTx.wordCount = 0;
        m_activeCompactTx.errorCount = 0;
        m_hasActiveCompactLastWord = false;
        ++m_nextTransactionId;
        m_activeTxIndex = 0;
    } else {
        SpiDecodedTransaction tx;
        tx.transactionId = m_nextTransactionId++;
        tx.startSample = startSample;
        tx.endSample = startSample + 1ULL;
        tx.startTimeMs = sampleToMs(tx.startSample);
        tx.endTimeMs = sampleToMs(tx.endSample);
        tx.firstWordIdx = m_words.size();
        tx.wordCount = 0;
        tx.errorCount = 0;

        m_activeTxIndex = m_transactions.size();
        m_transactions.append(tx);
    }
    m_inTransaction = true;
    m_hasSampleEdgeInTx = false;
    m_bitAccCount = 0;
    m_mosiShift = 0;
    m_misoShift = 0;
    m_wordStartSample = startSample;
    m_wordLastEdgeSample = startSample;
    m_wordGlitchFlag = false;
}

void SpiBusStreamDecoder::flushIncompleteWord(quint64 endSample)
{
    if (!m_inTransaction || m_activeTxIndex < 0 || m_bitAccCount <= 0)
        return;

    const int wordBits = qBound(4, m_cfg.wordBits, 32);
    if (m_bitAccCount >= wordBits)
        return;

    quint64 wEnd = m_wordLastEdgeSample + 1ULL;
    if (m_bitAccCount > 1 && m_wordLastEdgeSample > m_wordStartSample) {
        const quint64 avgBit = (m_wordLastEdgeSample - m_wordStartSample) / quint64(m_bitAccCount - 1);
        wEnd = m_wordLastEdgeSample + qMax<quint64>(1ULL, avgBit / 2ULL);
    }
    if (endSample > m_wordStartSample && wEnd > endSample)
        wEnd = endSample;
    wEnd = qMax(m_wordStartSample + 1ULL, wEnd);

    const quint32 partialMask = (1u << m_bitAccCount) - 1u;
    const bool hMosi = m_cfg.hasMosi();
    const quint32 mosiVal = hMosi ? (m_mosiShift & partialMask) : 0u;
    const bool hMiso = m_cfg.hasMiso();
    const quint32 misoVal = hMiso ? (m_misoShift & partialMask) : 0u;

    if (m_compactMode) {
        if (m_hasActiveCompactLastWord) {
            if (m_activeCompactLastWord.endSample() > m_wordStartSample) {
                const quint64 clampedEnd = qMax(m_activeCompactLastWord.startSample + 1ULL, m_wordStartSample);
                m_activeCompactLastWord.spanSamples = quint32(qMin<quint64>(
                    clampedEnd - m_activeCompactLastWord.startSample, quint64(std::numeric_limits<quint32>::max())));
            }
            m_compactWordBatch.push_back(m_activeCompactLastWord);
            if (m_compactWordBatch.size() >= 4096u) {
                if (m_compactWordSink) m_compactWordSink(m_compactWordBatch.data(), m_compactWordBatch.size());
                m_compactWordBatch.clear();
            }
        }
        CompactSpiWord cw;
        cw.startSample = m_wordStartSample;
        cw.spanSamples = quint32(qMin<quint64>(wEnd - m_wordStartSample, quint64(std::numeric_limits<quint32>::max())));
        cw.transactionId = quint32(m_nextTransactionId - 1);
        cw.mosiValue = mosiVal;
        cw.misoValue = misoVal;
        cw.bitCount = quint8(m_bitAccCount);
        cw.flags = quint8((hMosi ? CompactSpiWord::FlagHasMosi : 0u) |
                          (hMiso ? CompactSpiWord::FlagHasMiso : 0u) |
                          CompactSpiWord::FlagIncomplete |
                          (m_wordGlitchFlag ? CompactSpiWord::FlagClkGlitch : 0u));
        m_activeCompactLastWord = cw;
        m_hasActiveCompactLastWord = true;
        ++m_globalWordCursor;
        ++m_emittedWords;
        m_maxWordDurationMs = qMax(m_maxWordDurationMs, sampleToMs(wEnd) - sampleToMs(m_wordStartSample));
        m_activeCompactTx.wordCount += 1u;
        m_activeCompactTx.errorCount += 1u;
        m_activeCompactTx.endSample = qMax(m_activeCompactTx.endSample, wEnd);

        m_bitAccCount = 0;
        m_mosiShift = 0;
        m_misoShift = 0;
        m_wordGlitchFlag = false;
        return;
    }

    SpiDecodedWord w;
    w.transactionId = m_transactions.at(m_activeTxIndex).transactionId;
    w.startSample = m_wordStartSample;
    w.endSample = wEnd;
    w.startTimeMs = sampleToMs(w.startSample);
    w.endTimeMs = sampleToMs(w.endSample);
    w.hasMosi = hMosi;
    w.mosiValue = mosiVal;
    w.hasMiso = hMiso;
    w.misoValue = misoVal;
    w.bitCount = m_bitAccCount;
    w.incompleteWord = true;
    w.clkGlitchWarning = m_wordGlitchFlag;

    SpiDecodedTransaction &tx = m_transactions[m_activeTxIndex];
    if (tx.wordCount > 0 && !m_words.isEmpty() &&
        m_words.last().transactionId == tx.transactionId &&
        m_words.last().endSample > w.startSample) {
        m_words.last().endSample = qMax(m_words.last().startSample + 1ULL, w.startSample);
        m_words.last().endTimeMs = sampleToMs(m_words.last().endSample);
    }

    m_words.append(w);
    ++m_emittedWords;
    m_maxWordDurationMs = qMax(m_maxWordDurationMs, w.endTimeMs - w.startTimeMs);

    if (w.hasMosi) {
        appendHexWord(tx.mosiHexText, w.mosiValue, w.bitCount);
        appendAsciiWord(tx.mosiAsciiText, w.mosiValue, w.bitCount);
    }
    if (w.hasMiso) {
        appendHexWord(tx.misoHexText, w.misoValue, w.bitCount);
        appendAsciiWord(tx.misoAsciiText, w.misoValue, w.bitCount);
    }
    tx.wordCount += 1;
    tx.errorCount += 1;
    tx.endSample = qMax(tx.endSample, w.endSample);
    tx.endTimeMs = sampleToMs(tx.endSample);

    m_bitAccCount = 0;
    m_mosiShift = 0;
    m_misoShift = 0;
    m_wordGlitchFlag = false;
}

void SpiBusStreamDecoder::closeActiveTransaction(quint64 endSample)
{
    if (!m_inTransaction || m_activeTxIndex < 0)
        return;

    if (m_bitAccCount > 0)
        flushIncompleteWord(endSample);

    if (m_compactMode) {
        if (m_activeCompactTx.wordCount == 0) {
            if (m_nextTransactionId > 0) --m_nextTransactionId;
        } else {
            if (m_hasActiveCompactLastWord) {
                if (m_cfg.hasCs() && endSample > m_activeCompactLastWord.startSample &&
                    m_activeCompactLastWord.endSample() > endSample) {
                    const quint64 clampedEnd = qMax(m_activeCompactLastWord.startSample + 1ULL, endSample);
                    m_activeCompactLastWord.spanSamples = quint32(qMin<quint64>(
                        clampedEnd - m_activeCompactLastWord.startSample, quint64(std::numeric_limits<quint32>::max())));
                }
                const quint64 lastWordEnd = m_activeCompactLastWord.endSample();
                m_compactWordBatch.push_back(m_activeCompactLastWord);
                m_hasActiveCompactLastWord = false;
                if (m_compactWordBatch.size() >= 4096u) {
                    if (m_compactWordSink) m_compactWordSink(m_compactWordBatch.data(), m_compactWordBatch.size());
                    m_compactWordBatch.clear();
                }
                if (m_cfg.hasCs())
                    m_activeCompactTx.endSample = qMax(endSample, lastWordEnd);
                else
                    m_activeCompactTx.endSample = qMax(m_activeCompactTx.startSample + 1ULL, lastWordEnd);
            } else {
                m_activeCompactTx.endSample = qMax(m_activeCompactTx.startSample + 1ULL, endSample);
            }
            m_compactTxBatch.push_back(m_activeCompactTx);
            ++m_emittedTxs;
            if (m_compactTxBatch.size() >= 1024u) {
                if (m_compactTxSink) m_compactTxSink(m_compactTxBatch.data(), m_compactTxBatch.size());
                m_compactTxBatch.clear();
            }
        }
        m_inTransaction = false;
        m_activeTxIndex = -1;
        m_hasSampleEdgeInTx = false;
        m_bitAccCount = 0;
        m_mosiShift = 0;
        m_misoShift = 0;
        m_wordGlitchFlag = false;
        return;
    }

    SpiDecodedTransaction &tx = m_transactions[m_activeTxIndex];
    if (tx.wordCount == 0) {
        m_transactions.removeAt(m_activeTxIndex);
        if (m_nextTransactionId > 0)
            --m_nextTransactionId;
    } else {
        if (!m_words.isEmpty() && m_words.last().transactionId == tx.transactionId) {
            if (m_cfg.hasCs() && endSample > m_words.last().startSample && m_words.last().endSample > endSample) {
                m_words.last().endSample = qMax(m_words.last().startSample + 1ULL, endSample);
                m_words.last().endTimeMs = sampleToMs(m_words.last().endSample);
            }
            if (m_cfg.hasCs()) {
                tx.endSample = qMax(endSample, m_words.last().endSample);
            } else {
                tx.endSample = qMax(tx.startSample + 1ULL, m_words.last().endSample);
            }
        } else {
            tx.endSample = qMax(tx.startSample + 1ULL, endSample);
        }
        tx.endTimeMs = sampleToMs(tx.endSample);
        tx.statusText = (tx.errorCount == 0)
            ? QStringLiteral("正常")
            : QStringLiteral("%1 处错误").arg(tx.errorCount);
        ++m_emittedTxs;
    }

    m_inTransaction = false;
    m_activeTxIndex = -1;
    m_hasSampleEdgeInTx = false;
    m_bitAccCount = 0;
    m_mosiShift = 0;
    m_misoShift = 0;
    m_wordGlitchFlag = false;
}

void SpiBusStreamDecoder::processAlignedSample(
    quint64 sampleIdx, int sclk, int mosi, int miso, int cs, bool sclkGlitch)
{
    m_lastProcessedSample = sampleIdx;
    const int activeLevel = m_cfg.csActiveLow ? 0 : 1;

    if (!m_hasPrevSample) {
        m_hasPrevSample = true;
        m_prevSclk = sclk;
        m_prevCs = cs;
        if (m_cfg.hasCs() && cs == activeLevel)
            startNewTransaction(sampleIdx);
        return;
    }

    const bool risingEdge = (m_prevSclk == 0 && sclk == 1);
    const bool fallingEdge = (m_prevSclk == 1 && sclk == 0);
    const bool sampleOnRising = (m_cfg.cpol == m_cfg.cpha);
    const bool isSampleEdge = sampleOnRising ? risingEdge : fallingEdge;

    if (m_cfg.hasCs()) {
        const bool csWasActive = (m_prevCs == activeLevel);
        const bool csIsActive = (cs == activeLevel);
        if (!csWasActive && csIsActive)
            startNewTransaction(sampleIdx);
        else if (csWasActive && !csIsActive)
            closeActiveTransaction(sampleIdx);
    } else if (isSampleEdge) {
        if (!m_inTransaction) {
            startNewTransaction(sampleIdx);
        } else if (m_hasSampleEdgeInTx && (sampleIdx - m_lastSampleEdgeIdx) > m_idleTimeoutSamples) {
            closeActiveTransaction(m_lastSampleEdgeIdx + 1ULL);
            startNewTransaction(sampleIdx);
        }
    }

    if (m_inTransaction) {
        if (risingEdge) {
            if (m_hasPrevFalling && sampleIdx > m_prevFallingSample && m_halfPeriodSamples.size() < 65536)
                m_halfPeriodSamples.append(double(sampleIdx - m_prevFallingSample));
            m_prevRisingSample = sampleIdx;
            m_hasPrevRising = true;
        } else if (fallingEdge) {
            if (m_hasPrevRising && sampleIdx > m_prevRisingSample && m_halfPeriodSamples.size() < 65536)
                m_halfPeriodSamples.append(double(sampleIdx - m_prevRisingSample));
            m_prevFallingSample = sampleIdx;
            m_hasPrevFalling = true;
        }
    }

    if (m_inTransaction && isSampleEdge) {
        if (m_bitAccCount == 0) {
            m_mosiShift = 0;
            m_misoShift = 0;
            m_wordStartSample = sampleIdx;
            m_wordGlitchFlag = false;
        }

        if (m_cfg.bitOrder == SerialBitOrder::MsbFirst) {
            m_mosiShift = (m_mosiShift << 1) | quint32(mosi & 1);
            m_misoShift = (m_misoShift << 1) | quint32(miso & 1);
        } else {
            m_mosiShift |= (quint32(mosi & 1) << m_bitAccCount);
            m_misoShift |= (quint32(miso & 1) << m_bitAccCount);
        }
        ++m_bitAccCount;
        m_wordLastEdgeSample = sampleIdx;
        if (sclkGlitch)
            m_wordGlitchFlag = true;

        m_lastSampleEdgeIdx = sampleIdx;
        m_hasSampleEdgeInTx = true;

        const int wordBits = qBound(4, m_cfg.wordBits, 32);
        if (m_bitAccCount >= wordBits) {
            const quint64 avgBit = (wordBits > 1 && m_wordLastEdgeSample > m_wordStartSample)
                ? (m_wordLastEdgeSample - m_wordStartSample) / quint64(wordBits - 1)
                : 2ULL;
            const quint64 wEnd = qMax(m_wordStartSample + 1ULL, m_wordLastEdgeSample + qMax<quint64>(1ULL, avgBit / 2ULL));
            const quint32 fullMask = (wordBits == 32) ? 0xFFFFFFFFu : ((1u << wordBits) - 1u);
            const bool hMosi = m_cfg.hasMosi();
            const quint32 mosiVal = hMosi ? (m_mosiShift & fullMask) : 0u;
            const bool hMiso = m_cfg.hasMiso();
            const quint32 misoVal = hMiso ? (m_misoShift & fullMask) : 0u;

            if (m_compactMode) {
                if (m_hasActiveCompactLastWord) {
                    if (m_activeCompactLastWord.endSample() > m_wordStartSample) {
                        const quint64 clampedEnd = qMax(m_activeCompactLastWord.startSample + 1ULL, m_wordStartSample);
                        m_activeCompactLastWord.spanSamples = quint32(qMin<quint64>(
                            clampedEnd - m_activeCompactLastWord.startSample, quint64(std::numeric_limits<quint32>::max())));
                    }
                    m_compactWordBatch.push_back(m_activeCompactLastWord);
                    if (m_compactWordBatch.size() >= 4096u) {
                        if (m_compactWordSink) m_compactWordSink(m_compactWordBatch.data(), m_compactWordBatch.size());
                        m_compactWordBatch.clear();
                    }
                }
                CompactSpiWord cw;
                cw.startSample = m_wordStartSample;
                cw.spanSamples = quint32(qMin<quint64>(wEnd - m_wordStartSample, quint64(std::numeric_limits<quint32>::max())));
                cw.transactionId = quint32(m_nextTransactionId - 1);
                cw.mosiValue = mosiVal;
                cw.misoValue = misoVal;
                cw.bitCount = quint8(wordBits);
                cw.flags = quint8((hMosi ? CompactSpiWord::FlagHasMosi : 0u) |
                                  (hMiso ? CompactSpiWord::FlagHasMiso : 0u) |
                                  (m_wordGlitchFlag ? CompactSpiWord::FlagClkGlitch : 0u));
                m_activeCompactLastWord = cw;
                m_hasActiveCompactLastWord = true;
                ++m_globalWordCursor;
                ++m_emittedWords;
                m_maxWordDurationMs = qMax(m_maxWordDurationMs, sampleToMs(wEnd) - sampleToMs(m_wordStartSample));
                m_activeCompactTx.wordCount += 1u;
                if (m_wordGlitchFlag) m_activeCompactTx.errorCount += 1u;
                m_activeCompactTx.endSample = qMax(m_activeCompactTx.endSample, wEnd);

                m_bitAccCount = 0;
                m_mosiShift = 0;
                m_misoShift = 0;
                m_wordGlitchFlag = false;
            } else {
                SpiDecodedTransaction &tx = m_transactions[m_activeTxIndex];
                SpiDecodedWord w;
                w.transactionId = tx.transactionId;
                w.startSample = m_wordStartSample;
                w.endSample = wEnd;
                w.startTimeMs = sampleToMs(w.startSample);
                w.endTimeMs = sampleToMs(w.endSample);
                w.hasMosi = hMosi;
                w.mosiValue = mosiVal;
                w.hasMiso = hMiso;
                w.misoValue = misoVal;
                w.bitCount = wordBits;
                w.incompleteWord = false;
                w.clkGlitchWarning = m_wordGlitchFlag;

                if (tx.wordCount > 0 && !m_words.isEmpty() &&
                    m_words.last().transactionId == tx.transactionId &&
                    m_words.last().endSample > w.startSample) {
                    m_words.last().endSample = qMax(m_words.last().startSample + 1ULL, w.startSample);
                    m_words.last().endTimeMs = sampleToMs(m_words.last().endSample);
                }

                m_words.append(w);
                ++m_emittedWords;
                m_maxWordDurationMs = qMax(m_maxWordDurationMs, w.endTimeMs - w.startTimeMs);

                if (w.hasMosi) {
                    appendHexWord(tx.mosiHexText, w.mosiValue, wordBits);
                    appendAsciiWord(tx.mosiAsciiText, w.mosiValue, wordBits);
                }
                if (w.hasMiso) {
                    appendHexWord(tx.misoHexText, w.misoValue, wordBits);
                    appendAsciiWord(tx.misoAsciiText, w.misoValue, wordBits);
                }
                tx.wordCount += 1;
                if (w.hasError())
                    tx.errorCount += 1;
                tx.endSample = qMax(tx.endSample, w.endSample);
                tx.endTimeMs = sampleToMs(tx.endSample);

                m_bitAccCount = 0;
                m_mosiShift = 0;
                m_misoShift = 0;
                m_wordGlitchFlag = false;
            }
        }
    }

    m_prevSclk = sclk;
    m_prevCs = cs;
}

void SpiBusStreamDecoder::computeSignalMeta(double sampleRate, const QVector<double> &halfPeriods,
                                            double maxWordDurMs, SpiDecodeResult &out)
{
    out.valid = true;
    out.sampleRate = sampleRate;
    out.maxWordDurationMs = maxWordDurMs;
    out.measuredSclkHz = 0.0;
    out.samplesPerSclk = 0.0;
    out.summaryNote.clear();

    if (halfPeriods.isEmpty())
        return;

    QVector<double> work = halfPeriods;
    const int q25Idx = work.size() / 4;
    std::nth_element(work.begin(), work.begin() + q25Idx, work.end());
    const double refHalf = work.at(q25Idx);
    if (refHalf <= 0.0)
        return;

    QVector<double> inliers;
    inliers.reserve(work.size());
    for (double hp : work) {
        if (hp >= 0.5 * refHalf && hp <= 3.0 * refHalf)
            inliers.append(hp);
    }
    if (inliers.isEmpty())
        inliers = std::move(work);

    const int n = inliers.size();
    const int mid = n / 2;
    std::nth_element(inliers.begin(), inliers.begin() + mid, inliers.end());
    double medianHalf = inliers.at(mid);
    if ((n & 1) == 0) {
        const double prevMax = *std::max_element(inliers.cbegin(), inliers.cbegin() + mid);
        medianHalf = 0.5 * (prevMax + medianHalf);
    }

    double sumHalf = 0.0;
    int cntHalf = 0;
    for (double hp : inliers) {
        if (hp >= 0.7 * medianHalf && hp <= 1.4 * medianHalf) {
            sumHalf += hp;
            ++cntHalf;
        }
    }
    const double estHalf = (cntHalf > 0) ? (sumHalf / double(cntHalf)) : medianHalf;
    const double periodSamples = 2.0 * estHalf;
    if (periodSamples > 0.0) {
        out.samplesPerSclk = periodSamples;
        out.measuredSclkHz = sampleRate / periodSamples;
        if (out.samplesPerSclk < 2.0)
            out.summaryNote = QStringLiteral("采样率不足 (<2点/SCLK)");
        else if (out.samplesPerSclk < 4.0)
            out.summaryNote = QStringLiteral("过采样偏低 (<4点/SCLK)");
    }
}

void SpiBusStreamDecoder::fillResultMeta(SpiDecodeResult &out) const
{
    computeSignalMeta(m_sampleRate, m_halfPeriodSamples, m_maxWordDurationMs, out);
}

namespace SpiDecoder
{

double estimateThreshold(const QVector<double> &samples, double *outHysteresis)
{
    if (samples.size() < 4) {
        if (outHysteresis)
            *outHysteresis = 0.20;
        return 0.0;
    }
    const int step = qMax(1, samples.size() / 8192);
    QVector<double> sorted;
    sorted.reserve((samples.size() + step - 1) / step);
    for (int i = 0; i < samples.size(); i += step)
        sorted.append(samples.at(i));
    std::sort(sorted.begin(), sorted.end());
    const double lo = sorted.at(qBound(0, sorted.size() * 2 / 100, sorted.size() - 1));
    const double hi = sorted.at(qBound(0, sorted.size() * 98 / 100, sorted.size() - 1));
    const double span = hi - lo;
    if (outHysteresis)
        *outHysteresis = (span > 0.1) ? qBound(0.05, span * 0.08, 1.0) : 0.20;
    return 0.5 * (lo + hi);
}

QString formatValue(quint32 val, SerialDisplayRadix radix, int bits)
{
    const int clampedBits = qBound(1, bits, 32);
    const quint32 mask = (clampedBits == 32) ? 0xFFFFFFFFu : ((1u << clampedBits) - 1u);
    const quint32 v = val & mask;
    const int hexWidth = (clampedBits + 3) / 4;

    switch (radix) {
    case SerialDisplayRadix::Hex:
        return QStringLiteral("%1").arg(v, hexWidth, 16, QLatin1Char('0')).toUpper();
    case SerialDisplayRadix::Ascii:
        if (clampedBits <= 8) {
            const quint8 b = static_cast<quint8>(v & 0xFFu);
            if (b >= 0x20 && b <= 0x7E)
                return QStringLiteral("'%1'").arg(QChar(b));
            if (b == '\r') return QStringLiteral("\\r");
            if (b == '\n') return QStringLiteral("\\n");
            if (b == '\t') return QStringLiteral("\\t");
        }
        return QStringLiteral("0x%1").arg(v, hexWidth, 16, QLatin1Char('0')).toUpper();
    case SerialDisplayRadix::Dec:
        return QString::number(v);
    case SerialDisplayRadix::Bin:
        return QStringLiteral("%1").arg(v, clampedBits, 2, QLatin1Char('0'));
    }
    return {};
}

QString formatTimestampMs(double ms, qint64 baseEpochNs)
{
    if (baseEpochNs >= 0) {
        const qint64 totalNs = baseEpochNs + qRound64(ms * 1e6);
        qint64 totalSec = totalNs / 1000000000LL;
        qint64 subNs = totalNs % 1000000000LL;
        if (subNs < 0) {
            subNs += 1000000000LL;
            --totalSec;
        }
        const QDateTime dt = QDateTime::fromSecsSinceEpoch(totalSec, Qt::UTC);
        const int millis = int(subNs / 1000000LL);
        const int micros = int((subNs / 1000LL) % 1000LL);
        const int nanos = int(subNs % 1000LL);
        return QStringLiteral("%1.%2.%3.%4")
            .arg(dt.toString(QStringLiteral("HH:mm:ss")))
            .arg(millis, 3, 10, QLatin1Char('0'))
            .arg(micros, 3, 10, QLatin1Char('0'))
            .arg(nanos, 3, 10, QLatin1Char('0'));
    }

    const double absMs = std::abs(ms);
    if (absMs == 0.0)
        return QStringLiteral("0.000 µs");
    if (absMs < 0.001)
        return QStringLiteral("%1 ns").arg(ms * 1e6, 0, 'f', 1);
    if (absMs < 1.0)
        return QStringLiteral("%1 µs").arg(ms * 1e3, 0, 'f', 3);
    if (absMs < 1000.0)
        return QStringLiteral("%1 ms").arg(ms, 0, 'f', 4);
    return QStringLiteral("%1 s").arg(ms / 1000.0, 0, 'f', 6);
}

SpiDecodeResult decodeBuffer(const SpiDecoderConfig &cfg,
                             double sampleRate,
                             double baseTimeMs,
                             const QVector<double> &sclkPhys,
                             const QVector<double> &mosiPhys,
                             const QVector<double> &misoPhys,
                             const QVector<double> &csPhys)
{
    SpiDecodeResult res;
    if (!cfg.enabled || sampleRate <= 0.0 || !cfg.isChannelConfigValid() || sclkPhys.size() < 2)
        return res;

    const int n = sclkPhys.size();
    const double *mosiPtr = (cfg.hasMosi() && mosiPhys.size() == n) ? mosiPhys.constData() : nullptr;
    const double *misoPtr = (cfg.hasMiso() && misoPhys.size() == n) ? misoPhys.constData() : nullptr;
    const double *csPtr   = (cfg.hasCs()   && csPhys.size() == n)   ? csPhys.constData()   : nullptr;
    if (!mosiPtr && !misoPtr)
        return res;

    SpiDecoderConfig effCfg = cfg;
    if (!mosiPtr) effCfg.mosiCh = -1;
    if (!misoPtr) effCfg.misoCh = -1;
    if (!csPtr)   effCfg.csCh = -1;

    SpiBusStreamDecoder dec;
    dec.begin(effCfg, sampleRate, baseTimeMs);
    dec.feed(sclkPhys.constData(), mosiPtr, misoPtr, csPtr, n, 0);
    dec.finish();

    res.words = dec.takeWords();
    res.transactions = dec.takeTransactions();
    dec.fillResultMeta(res);
    return res;
}

SpiDecodeResult decodeRawCapture(const SpiDecoderConfig &cfg,
                                 double sampleRate,
                                 double baseTimeMs,
                                 const RawChannelInput &sclk,
                                 const RawChannelInput &mosi,
                                 const RawChannelInput &miso,
                                 const RawChannelInput &cs)
{
    SpiDecodeResult res;
    if (!cfg.enabled || sampleRate <= 0.0 || !cfg.isChannelConfigValid() || sclk.samples.size() < 2)
        return res;

    const int total = sclk.effectiveCount();
    if (total < 2)
        return res;
    const bool useMosi = cfg.hasMosi() && (mosi.effectiveCount() == total);
    const bool useMiso = cfg.hasMiso() && (miso.effectiveCount() == total);
    const bool useCs   = cfg.hasCs()   && (cs.effectiveCount() == total);
    if (!useMosi && !useMiso)
        return res;

    SpiDecoderConfig effCfg = cfg;
    if (!useMosi) effCfg.mosiCh = -1;
    if (!useMiso) effCfg.misoCh = -1;
    if (!useCs)   effCfg.csCh = -1;

    SpiBusStreamDecoder dec;
    dec.begin(effCfg, sampleRate, baseTimeMs);

    auto canFastI16 = [&](const RawChannelInput &in, SpiBusStreamDecoder::RawChannelSpec &spec) -> bool {
        const bool gnd = (in.cparams.coupling == CouplingMode::GND);
        const bool softAc = (!gnd && in.cparams.coupling == CouplingMode::AC && !in.cparams.hardwareAcApplied);
        const bool bw = (!gnd && total >= 3 && in.cparams.bwLimitHz > 0 && in.cparams.sampleRate > 0.0 &&
                         double(in.cparams.bwLimitHz) < in.cparams.sampleRate * 0.48);
        if (softAc || bw) return false;
        spec.grounded = gnd;
        spec.scale = ScopeDsp::effectiveScale(in.cparams);
        spec.offset = in.cparams.offsetV;
        return true;
    };

    SpiBusStreamDecoder::RawChannelSpec sSclk, sMosi, sMiso, sCs;
    const bool allFastI16 = canFastI16(sclk, sSclk) &&
                            (!useMosi || canFastI16(mosi, sMosi)) &&
                            (!useMiso || canFastI16(miso, sMiso)) &&
                            (!useCs   || canFastI16(cs, sCs));
    if (allFastI16) {
        dec.feedRawI16(sclk.samples.constData(), sSclk,
                       useMosi ? mosi.samples.constData() : nullptr, sMosi,
                       useMiso ? miso.samples.constData() : nullptr, sMiso,
                       useCs   ? cs.samples.constData()   : nullptr, sCs,
                       total, 0);
        dec.finish();
        res.words = dec.takeWords();
        res.transactions = dec.takeTransactions();
        dec.fillResultMeta(res);
        return res;
    }

    StreamChannelConditioner condSclk, condMosi, condMiso, condCs;
    condSclk.init(sclk);
    if (useMosi) condMosi.init(mosi);
    if (useMiso) condMiso.init(miso);
    if (useCs)   condCs.init(cs);

    constexpr int kChunk = 65536;
    QVector<double> bufSclk, bufMosi, bufMiso, bufCs;
    const qint16 *rawSclk = sclk.samples.constData();
    const qint16 *rawMosi = useMosi ? mosi.samples.constData() : nullptr;
    const qint16 *rawMiso = useMiso ? miso.samples.constData() : nullptr;
    const qint16 *rawCs   = useCs   ? cs.samples.constData()   : nullptr;

    for (int off = 0; off < total; off += kChunk) {
        const int n = qMin(kChunk, total - off);
        condSclk.convertChunk(rawSclk + off, n, bufSclk);
        const double *mosiPtr = nullptr;
        const double *misoPtr = nullptr;
        const double *csPtr = nullptr;
        if (rawMosi) {
            condMosi.convertChunk(rawMosi + off, n, bufMosi);
            mosiPtr = bufMosi.constData();
        }
        if (rawMiso) {
            condMiso.convertChunk(rawMiso + off, n, bufMiso);
            misoPtr = bufMiso.constData();
        }
        if (rawCs) {
            condCs.convertChunk(rawCs + off, n, bufCs);
            csPtr = bufCs.constData();
        }
        dec.feed(bufSclk.constData(), mosiPtr, misoPtr, csPtr, n, quint64(off));
    }
    dec.finish();

    res.words = dec.takeWords();
    res.transactions = dec.takeTransactions();
    dec.fillResultMeta(res);
    return res;
}

SpiDecodeResult decodeSmbRecording(const SmbReplayRecording &record,
                                   const SpiDecoderConfig &cfg,
                                   const std::array<ChannelScaling, 32> &scaling,
                                   double triggerTimeMs,
                                   const std::atomic_bool *cancel,
                                   const std::function<void(int percent)> &onProgress)
{
    std::function<void(const SerialDecoder::FullDecodeProgressInfo &)> wrapped;
    if (onProgress) {
        wrapped = [onProgress](const SerialDecoder::FullDecodeProgressInfo &info) {
            onProgress(info.percent);
        };
    }
    return decodeSmbRecordingEx(record, cfg, scaling, triggerTimeMs, cancel, wrapped, nullptr, false);
}

SpiDecodeResult decodeSmbRecordingEx(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress,
    const std::function<void(const std::shared_ptr<const SpiDecodeStore> &store)> &onStoreReady,
    bool usePersistentCache,
    bool forceReparse)
{
    return SmbProtocolEngine::decodeSpiRecording(
        record, cfg, scaling, triggerTimeMs, cancel, onProgress, onStoreReady, usePersistentCache, forceReparse);
}

void synthesizeTestWaveform(const SpiDecoderConfig &cfg,
                            const QVector<SpiSynthTransaction> &transactions,
                            double sclkHz,
                            double sampleRate,
                            QVector<double> &outSclk,
                            QVector<double> &outMosi,
                            QVector<double> &outMiso,
                            QVector<double> &outCs,
                            bool injectSingleSampleGlitch,
                            double highV,
                            double lowV,
                            double sclkHighV)
{
    outSclk.clear();
    outMosi.clear();
    outMiso.clear();
    outCs.clear();
    if (sampleRate <= 0.0 || sclkHz <= 0.0 || transactions.isEmpty())
        return;

    const int cpol = cfg.cpol & 1;
    const int cpha = cfg.cpha & 1;
    const int wordBits = qBound(4, cfg.wordBits, 32);
    const int csIdle = cfg.csActiveLow ? 1 : 0;
    const int csActive = 1 - csIdle;
    const double clkHiV = (sclkHighV > 0.0) ? sclkHighV : highV;

    const double period = qMax(2.0, sampleRate / sclkHz);
    const double halfPeriod = 0.5 * period;
    const int leadIdle = qMax(16, int(std::round(2.5 * period)));
    const int trailIdle = qMax(16, int(std::round(2.5 * period)));
    const double interGap = cfg.hasCs()
        ? double(qMax(16, int(std::round(3.0 * period))))
        : double(qMax<qint64>(int(std::round(4.0 * period)),
                              qRound64(cfg.idleTimeoutUs * 1e-6 * sampleRate) + qMax(8, int(std::round(2.0 * period)))));

    auto extractBit = [&](quint32 word, int bitIdxInWord) -> int {
        if (cfg.bitOrder == SerialBitOrder::MsbFirst)
            return int((word >> (wordBits - 1 - bitIdxInWord)) & 1u);
        return int((word >> bitIdxInWord) & 1u);
    };

    struct TxPlan {
        double tStart = 0.0;
        double tEnd = 0.0;
        QVector<int> mosiBits;
        QVector<int> misoBits;
    };
    QVector<TxPlan> plans;
    plans.reserve(transactions.size());

    double curT = double(leadIdle);
    for (int ti = 0; ti < transactions.size(); ++ti) {
        const auto &tx = transactions.at(ti);
        const int wordCount = qMax(tx.mosiWords.size(), tx.misoWords.size());
        if (wordCount <= 0)
            continue;
        TxPlan p;
        p.tStart = curT;
        for (int wi = 0; wi < wordCount; ++wi) {
            const quint32 mw = (wi < tx.mosiWords.size()) ? tx.mosiWords.at(wi) : 0u;
            const quint32 sw = (wi < tx.misoWords.size()) ? tx.misoWords.at(wi) : 0u;
            int nBits = wordBits;
            if (wi == wordCount - 1 && tx.truncateLastWordBits > 0)
                nBits = qBound(1, tx.truncateLastWordBits, wordBits - 1);
            for (int bi = 0; bi < nBits; ++bi) {
                p.mosiBits.append(extractBit(mw, bi));
                p.misoBits.append(extractBit(sw, bi));
            }
        }
        const int totalBits = p.mosiBits.size();
        // tFirstEdge = curT + halfPeriod; each bit takes 1 period, plus halfPeriod hold after last edge
        p.tEnd = curT + halfPeriod + double(totalBits) * period + halfPeriod;
        curT = p.tEnd + interGap;
        plans.append(std::move(p));
    }

    if (plans.isEmpty())
        return;

    const int totalSamples = int(std::ceil(plans.last().tEnd)) + trailIdle;
    QVector<int> sclkLogic(totalSamples, cpol);
    QVector<int> mosiLogic(totalSamples, 0);
    QVector<int> misoLogic(totalSamples, 0);
    QVector<int> csLogic(totalSamples, csIdle);

    auto fillRange = [&](QVector<int> &vec, double t0, double t1, int val) {
        const int i0 = qBound(0, int(std::llround(t0)), totalSamples);
        const int i1 = qBound(0, int(std::llround(t1)), totalSamples);
        for (int i = i0; i < i1; ++i)
            vec[i] = val;
    };

    for (const TxPlan &p : plans) {
        fillRange(csLogic, p.tStart, p.tEnd, csActive);
        const double tFirstEdge = p.tStart + halfPeriod;
        const int totalBits = p.mosiBits.size();
        for (int b = 0; b < totalBits; ++b) {
            const double tEdge0 = tFirstEdge + double(b) * period;
            const double tEdge1 = tEdge0 + halfPeriod;
            const double tNext = tEdge0 + period;
            fillRange(sclkLogic, tEdge0, tEdge1, 1 - cpol);
            fillRange(sclkLogic, tEdge1, tNext, cpol);

            if (cpha == 0) {
                const double tDataStart = (b == 0) ? p.tStart : (tEdge0 - halfPeriod);
                const double tDataEnd = tEdge1;
                fillRange(mosiLogic, tDataStart, tDataEnd, p.mosiBits.at(b));
                fillRange(misoLogic, tDataStart, tDataEnd, p.misoBits.at(b));
            } else {
                const double tDataStart = tEdge0;
                const double tDataEnd = tNext;
                fillRange(mosiLogic, tDataStart, tDataEnd, p.mosiBits.at(b));
                fillRange(misoLogic, tDataStart, tDataEnd, p.misoBits.at(b));
            }
        }
    }

    if (injectSingleSampleGlitch) {
        const int idleSclkGlitchIdx = qBound(2, leadIdle / 2, totalSamples - 3);
        sclkLogic[idleSclkGlitchIdx] = 1 - sclkLogic[idleSclkGlitchIdx];

        const int idleDataGlitchIdx = qBound(2, leadIdle / 2 + 2, totalSamples - 3);
        mosiLogic[idleDataGlitchIdx] = 1 - mosiLogic[idleDataGlitchIdx];
        misoLogic[idleDataGlitchIdx] = 1 - misoLogic[idleDataGlitchIdx];

        // 若采样速率足够高，还在首笔事务第 1 个采样点注入 1 点数据毛刺以验证 3 点去毛刺还原能力
        if (period >= 6.0 && !plans.isEmpty() && !plans.first().mosiBits.isEmpty()) {
            const double tSample0 = plans.first().tStart + halfPeriod + (cpha ? halfPeriod : 0.0);
            const int sampleIdx = int(std::llround(tSample0));
            if (sampleIdx >= 2 && sampleIdx + 2 < totalSamples &&
                mosiLogic[sampleIdx - 1] == mosiLogic[sampleIdx + 1]) {
                mosiLogic[sampleIdx] = 1 - mosiLogic[sampleIdx];
            }
        }
    }

    outSclk.resize(totalSamples);
    outMosi.resize(totalSamples);
    outMiso.resize(totalSamples);
    outCs.resize(totalSamples);
    for (int i = 0; i < totalSamples; ++i) {
        outSclk[i] = sclkLogic.at(i) ? clkHiV : lowV;
        outMosi[i] = mosiLogic.at(i) ? highV : lowV;
        outMiso[i] = misoLogic.at(i) ? highV : lowV;
        outCs[i]   = csLogic.at(i)   ? highV : lowV;
    }
}

} // namespace SpiDecoder
