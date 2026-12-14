#include "smb_protocol_engine.h"

#include "scope_simd.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QtEndian>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace SmbProtocolEngine {
namespace {

constexpr int     kSegmentHeaderBytes  = 64;
constexpr quint16 kSegmentHeaderVer    = 2;
constexpr quint32 kMaxBlockPoints      = 1048576u;
constexpr quint32 kDenseChunkBytes     = 4u * 1024u * 1024u; // 4 MiB/槽 × 2 = 8 MiB
constexpr quint64 kMaterializeLimit    = 100000ULL;          // <= 10 万项兼容填充旧 QVector
constexpr quint64 kMaxShardRamItems    = 500000ULL;          // 单分片内存封顶（约 8~16 MiB），超出自动溢写临时盘
constexpr quint32 kCoalesceGapSamples  = 65536u;
constexpr quint32 kPeekMaxSamples      = 65536u;
constexpr qint64  kProgressIntervalMs  = 180;

static std::atomic<quint64> g_ephemeralSeq{1};

void setWorkerLowPriority()
{
#ifdef Q_OS_WIN
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

bool isCancelled(const std::atomic_bool *cancel)
{
    return cancel && cancel->load(std::memory_order_relaxed);
}

bool isNetworkPath(const QString &path)
{
    if (path.startsWith(QLatin1String("\\\\")) || path.startsWith(QLatin1String("//")))
        return true;
#ifdef Q_OS_WIN
    if (path.size() >= 2 && path.at(1) == QLatin1Char(':')) {
        wchar_t root[4] = { path.at(0).unicode(), L':', L'\\', 0 };
        return GetDriveTypeW(root) == DRIVE_REMOTE;
    }
#endif
    return false;
}

void maybeYieldForInteractiveReplay(bool isNet, const std::atomic_bool *cancel)
{
    if (!isNet) return;
    if (msSinceLastInteractiveReplayIo() < 120) {
        if (!isCancelled(cancel))
            QThread::msleep(15);
    }
}

void hashPod(QCryptographicHash &h, const void *ptr, int len)
{
    h.addData(reinterpret_cast<const char *>(ptr), len);
}

template <typename T>
void hashVal(QCryptographicHash &h, const T &v)
{
    hashPod(h, &v, int(sizeof(T)));
}

void hashString(QCryptographicHash &h, const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    const quint32 len = quint32(utf8.size());
    hashVal(h, len);
    if (!utf8.isEmpty())
        h.addData(utf8);
}

double effectiveScale(const SerialDecoder::ChannelScaling &s)
{
    if (s.grounded) return 0.0;
    return s.inverted ? -s.scale : s.scale;
}

void bucketVoltageBounds(qint16 mn, qint16 mx,
                         const SerialDecoder::ChannelScaling &sc,
                         double &outLo, double &outHi)
{
    if (sc.grounded) {
        outLo = sc.offset;
        outHi = sc.offset;
        return;
    }
    const double s = sc.inverted ? -sc.scale : sc.scale;
    const double v1 = double(mn) * s + sc.offset;
    const double v2 = double(mx) * s + sc.offset;
    if (v1 <= v2) {
        outLo = v1;
        outHi = v2;
    } else {
        outLo = v2;
        outHi = v1;
    }
}

QString makeEphemeralKey(const char *tag)
{
    const quint64 seq = g_ephemeralSeq.fetch_add(1, std::memory_order_relaxed);
    return QStringLiteral("ephem_%1_%2").arg(QLatin1String(tag)).arg(seq);
}

// ============================================================================
// 活跃区间与 .ovw 稀疏预扫计划
// ============================================================================
struct ActiveSpan {
    quint32 start = 0; // 段内起始样点（含）
    quint32 end   = 0; // 段内结束样点（不含）
};

struct SegmentPlan {
    bool hasOvw = false;
    bool fullyActive = false;
    int firstSteadySclk = -1; // 无 CS SPI 用：-1 混合/未知, 0 恒低, 1 恒高
    int lastSteadySclk  = -1;
    QVector<ActiveSpan> spans;
    quint64 activeSamples  = 0;
    quint64 skippedSamples = 0;
};

void coalesceSpans(QVector<ActiveSpan> &spans, quint32 pointCount, quint32 coalesceGap)
{
    if (spans.isEmpty() || pointCount == 0) {
        spans.clear();
        return;
    }
    for (int i = 0; i < spans.size(); ++i) {
        if (spans[i].end > pointCount) spans[i].end = pointCount;
        if (spans[i].start > spans[i].end) spans[i].start = spans[i].end;
    }
    std::sort(spans.begin(), spans.end(), [](const ActiveSpan &a, const ActiveSpan &b) {
        if (a.start != b.start) return a.start < b.start;
        return a.end < b.end;
    });
    QVector<ActiveSpan> merged;
    merged.reserve(spans.size());
    for (int i = 0; i < spans.size(); ++i) {
        const ActiveSpan &s = spans.at(i);
        if (s.start >= s.end) continue;
        if (merged.isEmpty()) {
            merged.append(s);
        } else {
            ActiveSpan &back = merged.last();
            if (quint64(s.start) <= quint64(back.end) + quint64(coalesceGap)) {
                if (s.end > back.end) back.end = s.end;
            } else {
                merged.append(s);
            }
        }
    }
    spans = std::move(merged);
}

QVector<ActiveSpan> clipSpansToRange(const QVector<ActiveSpan> &spans, quint32 lo, quint32 hi)
{
    QVector<ActiveSpan> out;
    if (lo >= hi) return out;
    for (int i = 0; i < spans.size(); ++i) {
        const quint32 a = qMax(lo, spans.at(i).start);
        const quint32 b = qMin(hi, spans.at(i).end);
        if (a < b) {
            ActiveSpan s;
            s.start = a;
            s.end = b;
            out.append(s);
        }
    }
    return out;
}

void propagateMarginsAndSummarize(const SmbReplayRecording &record,
                                  QVector<SegmentPlan> &plans,
                                  quint32 marginSamples,
                                  bool checkSclkSeam)
{
    const int nSeg = plans.size();
    // 1. 跨段边界传播（防止跨段帧/事务在段首尾被误剪）
    for (int s = 0; s < nSeg; ++s) {
        const quint32 pts = record.segments.at(s).pointCount;
        if (pts == 0) continue;
        const bool touchStart = plans.at(s).fullyActive ||
            (!plans.at(s).spans.isEmpty() && plans.at(s).spans.first().start < marginSamples);
        const bool touchEnd = plans.at(s).fullyActive ||
            (!plans.at(s).spans.isEmpty() &&
             quint64(plans.at(s).spans.last().end) + quint64(marginSamples) > quint64(pts));
        if (touchStart && s > 0) {
            const quint32 prevPts = record.segments.at(s - 1).pointCount;
            if (prevPts > 0) {
                ActiveSpan tail;
                tail.start = (prevPts > marginSamples) ? (prevPts - marginSamples) : 0u;
                tail.end = prevPts;
                plans[s - 1].spans.append(tail);
            }
        }
        if (touchEnd && s + 1 < nSeg) {
            const quint32 nextPts = record.segments.at(s + 1).pointCount;
            if (nextPts > 0) {
                ActiveSpan head;
                head.start = 0u;
                head.end = qMin(nextPts, marginSamples);
                plans[s + 1].spans.append(head);
            }
        }
        if (checkSclkSeam && s > 0) {
            const int prevLast = plans.at(s - 1).lastSteadySclk;
            const int curFirst = plans.at(s).firstSteadySclk;
            if (prevLast < 0 || curFirst < 0 || prevLast != curFirst) {
                const quint32 prevPts = record.segments.at(s - 1).pointCount;
                if (prevPts > 0) {
                    ActiveSpan tail;
                    tail.start = (prevPts > marginSamples) ? (prevPts - marginSamples) : 0u;
                    tail.end = prevPts;
                    plans[s - 1].spans.append(tail);
                }
                ActiveSpan head;
                head.start = 0u;
                head.end = qMin(pts, marginSamples);
                plans[s].spans.append(head);
            }
        }
    }

    // 2. 合并相邻区间并统计活跃/跳过点数
    for (int s = 0; s < nSeg; ++s) {
        const quint32 pts = record.segments.at(s).pointCount;
        coalesceSpans(plans[s].spans, pts, kCoalesceGapSamples);
        quint64 active = 0;
        for (int i = 0; i < plans[s].spans.size(); ++i)
            active += quint64(plans[s].spans.at(i).end - plans[s].spans.at(i).start);
        plans[s].activeSamples = active;
        plans[s].skippedSamples = (pts > active) ? (quint64(pts) - active) : 0ULL;
        plans[s].fullyActive = (pts > 0 && active >= pts);
    }
}

QVector<SegmentPlan> buildSerialActivityPlan(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double sampleRate,
    bool isNet,
    const std::atomic_bool *cancel)
{
    const int nSeg = record.segments.size();
    QVector<SegmentPlan> plans(nSeg);
    if (nSeg == 0) return plans;

    const double spb = (cfg.baudRate > 0) ? (sampleRate / double(cfg.baudRate)) : 0.0;
    const int hasParity = (cfg.parity != SerialParity::None) ? 1 : 0;
    const double frameBits = 1.0 + qBound(5, cfg.dataBits, 9) + hasParity + qMax(1.0, cfg.stopBits);
    const quint32 maxFrameSamples = quint32(std::ceil((frameBits + 2.0) * qMax(2.0, spb))) + 64u;
    const quint32 margin = qMax<quint32>(4096u, maxFrameSamples * 4u);

    const double halfH = 0.5 * qMax(0.0, cfg.hysteresisV);
    const double vHiThr = cfg.thresholdV + halfH;
    const double vLoThr = cfg.thresholdV - halfH;
    const bool inv = cfg.invertLogic;

    const quint32 fileMask = record.info.channelMask;
    const bool txDiff = cfg.differential && cfg.chB >= 0 && cfg.chB < 32 && ((fileMask & (1u << cfg.chB)) != 0);
    const bool doRx = cfg.hasRxBus() && cfg.rxChA >= 0 && cfg.rxChA < 32 && ((fileMask & (1u << cfg.rxChA)) != 0);
    const bool rxDiff = doRx && cfg.differential && cfg.rxChB >= 0 && cfg.rxChB < 32 && ((fileMask & (1u << cfg.rxChB)) != 0);

    quint32 wantedMask = (1u << cfg.chA);
    if (txDiff) wantedMask |= (1u << cfg.chB);
    if (doRx)   wantedMask |= (1u << cfg.rxChA);
    if (rxDiff) wantedMask |= (1u << cfg.rxChB);

    auto scanOneSeg = [&](int s) {
        if (isCancelled(cancel)) return;
        const SmbReplaySegment &seg = record.segments.at(s);
        SegmentPlan &pl = plans[s];
        if (seg.pointCount == 0) return;

        quint32 bucketPts = 0;
        quint32 bucketCnt = 0;
        QVector<QVector<qint16>> mm;
        if (!readSegmentOverviewChannels(record, seg, wantedMask, bucketPts, bucketCnt, mm) ||
            bucketPts == 0 || bucketCnt == 0) {
            pl.hasOvw = false;
            pl.fullyActive = true;
            pl.spans.append(ActiveSpan{0u, seg.pointCount});
            return;
        }

        auto hasCh = [&](int ch) -> bool {
            return ch >= 0 && ch < mm.size() && mm.at(ch).size() >= int(bucketCnt * 2u);
        };
        if (!hasCh(cfg.chA) || (txDiff && !hasCh(cfg.chB)) ||
            (doRx && !hasCh(cfg.rxChA)) || (rxDiff && !hasCh(cfg.rxChB))) {
            pl.hasOvw = false;
            pl.fullyActive = true;
            pl.spans.append(ActiveSpan{0u, seg.pointCount});
            return;
        }

        pl.hasOvw = true;
        const qint16 *txA = mm.at(cfg.chA).constData();
        const qint16 *txB = txDiff ? mm.at(cfg.chB).constData() : nullptr;
        const qint16 *rxA = doRx   ? mm.at(cfg.rxChA).constData() : nullptr;
        const qint16 *rxB = rxDiff ? mm.at(cfg.rxChB).constData() : nullptr;

        auto busBucketStrictMark = [&](const qint16 *pA, int chA,
                                       const qint16 *pB, int chB, quint32 b) -> bool {
            double aLo = 0.0, aHi = 0.0;
            bucketVoltageBounds(pA[b * 2u], pA[b * 2u + 1u], scaling[size_t(chA)], aLo, aHi);
            if (!pB) {
                return inv ? (aHi <= vLoThr) : (aLo >= vHiThr);
            }
            double bLo = 0.0, bHi = 0.0;
            bucketVoltageBounds(pB[b * 2u], pB[b * 2u + 1u], scaling[size_t(chB)], bLo, bHi);
            const double diffLo = aLo - bHi;
            const double diffHi = aHi - bLo;
            return inv ? (diffHi <= vLoThr) : (diffLo >= vHiThr);
        };

        bool inRun = false;
        quint32 runStart = 0;
        for (quint32 b = 0; b < bucketCnt; ++b) {
            bool active = !busBucketStrictMark(txA, cfg.chA, txB, cfg.chB, b);
            if (!active && doRx)
                active = !busBucketStrictMark(rxA, cfg.rxChA, rxB, cfg.rxChB, b);
            const quint32 bStart = quint32(qMin<quint64>(seg.pointCount, quint64(b) * bucketPts));
            const quint32 bEnd   = quint32(qMin<quint64>(seg.pointCount, quint64(b + 1u) * bucketPts));
            if (active) {
                if (!inRun) {
                    inRun = true;
                    runStart = (bStart > margin) ? (bStart - margin) : 0u;
                }
            } else if (inRun) {
                const quint32 runEnd = quint32(qMin<quint64>(seg.pointCount, quint64(bStart) + margin));
                pl.spans.append(ActiveSpan{runStart, runEnd});
                inRun = false;
            }
            if (b + 1u == bucketCnt && inRun) {
                const quint32 runEnd = quint32(qMin<quint64>(seg.pointCount, quint64(bEnd) + margin));
                pl.spans.append(ActiveSpan{runStart, runEnd});
                inRun = false;
            }
        }
        // 如果 .ovw 覆盖点数小于 seg.pointCount（尾部残留未落桶），保守把尾部标活
        const quint64 covered = quint64(bucketCnt) * quint64(bucketPts);
        if (covered < quint64(seg.pointCount)) {
            const quint32 tailStart = (covered > margin) ? quint32(covered - margin) : 0u;
            pl.spans.append(ActiveSpan{tailStart, seg.pointCount});
        }
    };

    const int nWorkers = (!isNet && nSeg >= 16)
        ? qBound(2, int(std::thread::hardware_concurrency()), 4) : 1;
    if (nWorkers <= 1) {
        for (int s = 0; s < nSeg; ++s) scanOneSeg(s);
    } else {
        std::atomic<int> nextSeg{0};
        std::vector<std::thread> threads;
        threads.reserve(size_t(nWorkers));
        for (int w = 0; w < nWorkers; ++w) {
            threads.emplace_back([&]() {
                setWorkerLowPriority();
                for (;;) {
                    if (isCancelled(cancel)) break;
                    const int s = nextSeg.fetch_add(1, std::memory_order_relaxed);
                    if (s >= nSeg) break;
                    scanOneSeg(s);
                }
            });
        }
        for (auto &t : threads) t.join();
    }

    propagateMarginsAndSummarize(record, plans, margin, false);
    return plans;
}

QVector<SegmentPlan> buildSpiActivityPlan(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double sampleRate,
    bool isNet,
    const std::atomic_bool *cancel)
{
    const int nSeg = record.segments.size();
    QVector<SegmentPlan> plans(nSeg);
    if (nSeg == 0) return plans;

    const quint32 fileMask = record.info.channelMask;
    const bool useCs = cfg.hasCs() && ((fileMask & (1u << cfg.csCh)) != 0);
    const quint64 idleTimeoutSamples = qMax<quint64>(
        1ULL, quint64(qRound64(qMax(0.01, cfg.idleTimeoutUs) * 1e-6 * sampleRate)));
    const quint32 margin = useCs
        ? 4096u
        : quint32(qMin<quint64>(1048576ULL, qMax<quint64>(8192ULL, idleTimeoutSamples + 4096ULL)));

    const double halfH = 0.5 * qMax(0.0, cfg.hysteresisV);
    const double csHiThr = cfg.effectiveCsThresh() + halfH;
    const double csLoThr = cfg.effectiveCsThresh() - halfH;
    const double clkHiThr = cfg.effectiveSclkThresh() + halfH;
    const double clkLoThr = cfg.effectiveSclkThresh() - halfH;
    const int csIdle = cfg.csActiveLow ? 1 : 0;

    // 预扫仅需 1 个通道（有 CS 仅读 CS 行，无 CS 仅读 SCLK 行）
    const int probeCh = useCs ? cfg.csCh : cfg.sclkCh;
    const quint32 wantedMask = (1u << probeCh);

    auto scanOneSeg = [&](int s) {
        if (isCancelled(cancel)) return;
        const SmbReplaySegment &seg = record.segments.at(s);
        SegmentPlan &pl = plans[s];
        if (seg.pointCount == 0) return;

        quint32 bucketPts = 0;
        quint32 bucketCnt = 0;
        QVector<QVector<qint16>> mm;
        if (!readSegmentOverviewChannels(record, seg, wantedMask, bucketPts, bucketCnt, mm) ||
            bucketPts == 0 || bucketCnt == 0 ||
            probeCh < 0 || probeCh >= mm.size() || mm.at(probeCh).size() < int(bucketCnt * 2u)) {
            pl.hasOvw = false;
            pl.fullyActive = true;
            pl.spans.append(ActiveSpan{0u, seg.pointCount});
            return;
        }

        pl.hasOvw = true;
        const qint16 *pairs = mm.at(probeCh).constData();
        bool inRun = false;
        quint32 runStart = 0;
        int prevSteady = -1;

        for (quint32 b = 0; b < bucketCnt; ++b) {
            double vLo = 0.0, vHi = 0.0;
            bucketVoltageBounds(pairs[b * 2u], pairs[b * 2u + 1u], scaling[size_t(probeCh)], vLo, vHi);
            bool active = false;
            if (useCs) {
                const bool strictIdle = (csIdle == 1) ? (vLo >= csHiThr) : (vHi <= csLoThr);
                active = !strictIdle;
            } else {
                const int steady = (vLo >= clkHiThr) ? 1 : ((vHi <= clkLoThr) ? 0 : -1);
                if (b == 0) pl.firstSteadySclk = steady;
                if (b + 1u == bucketCnt) pl.lastSteadySclk = steady;
                active = (steady < 0) || (prevSteady >= 0 && steady != prevSteady);
                prevSteady = steady;
            }

            const quint32 bStart = quint32(qMin<quint64>(seg.pointCount, quint64(b) * bucketPts));
            const quint32 bEnd   = quint32(qMin<quint64>(seg.pointCount, quint64(b + 1u) * bucketPts));
            if (active) {
                if (!inRun) {
                    inRun = true;
                    runStart = (bStart > margin) ? (bStart - margin) : 0u;
                }
            } else if (inRun) {
                const quint32 runEnd = quint32(qMin<quint64>(seg.pointCount, quint64(bStart) + margin));
                pl.spans.append(ActiveSpan{runStart, runEnd});
                inRun = false;
            }
            if (b + 1u == bucketCnt && inRun) {
                const quint32 runEnd = quint32(qMin<quint64>(seg.pointCount, quint64(bEnd) + margin));
                pl.spans.append(ActiveSpan{runStart, runEnd});
                inRun = false;
            }
        }
        const quint64 covered = quint64(bucketCnt) * quint64(bucketPts);
        if (covered < quint64(seg.pointCount)) {
            const quint32 tailStart = (covered > margin) ? quint32(covered - margin) : 0u;
            pl.spans.append(ActiveSpan{tailStart, seg.pointCount});
            pl.lastSteadySclk = -1;
        }
    };

    const int nWorkers = (!isNet && nSeg >= 16)
        ? qBound(2, int(std::thread::hardware_concurrency()), 4) : 1;
    if (nWorkers <= 1) {
        for (int s = 0; s < nSeg; ++s) scanOneSeg(s);
    } else {
        std::atomic<int> nextSeg{0};
        std::vector<std::thread> threads;
        threads.reserve(size_t(nWorkers));
        for (int w = 0; w < nWorkers; ++w) {
            threads.emplace_back([&]() {
                setWorkerLowPriority();
                for (;;) {
                    if (isCancelled(cancel)) break;
                    const int s = nextSeg.fetch_add(1, std::memory_order_relaxed);
                    if (s >= nSeg) break;
                    scanOneSeg(s);
                }
            });
        }
        for (auto &t : threads) t.join();
    }

    propagateMarginsAndSummarize(record, plans, margin, !useCs);
    return plans;
}

// ============================================================================
// Win7 原生 Win32 OVERLAPPED 双缓冲 + 稀疏/窄通道并发异步流读器
// ============================================================================
struct SegmentReadHeader {
    bool valid = false;
    quint32 channelMask = 0;
    quint32 fileChCount = 0;
    quint16 headerLen = kSegmentHeaderBytes;
    quint32 pointCount = 0;
    quint64 fileSize = 0;
    int chSlot[32];

    SegmentReadHeader()
    {
        for (int i = 0; i < 32; ++i) chSlot[i] = -1;
    }
};

bool parseSegHeader(const quint8 *buf, quint64 fileSize, SegmentReadHeader &out)
{
    out = SegmentReadHeader{};
    if (std::memcmp(buf, "WD22", 4) != 0) return false;
    const quint16 ver = qFromLittleEndian<quint16>(buf + 4);
    const quint16 hlen = qFromLittleEndian<quint16>(buf + 6);
    if (ver != kSegmentHeaderVer || hlen != kSegmentHeaderBytes) return false;
    out.headerLen = hlen;
    out.channelMask = qFromLittleEndian<quint32>(buf + 24);
    out.pointCount = qFromLittleEndian<quint32>(buf + 40);
    out.fileSize = fileSize;
    int slot = 0;
    for (int ch = 0; ch < 32; ++ch) {
        if (out.channelMask & (1u << ch))
            out.chSlot[ch] = slot++;
    }
    out.fileChCount = quint32(slot);
    if (out.fileChCount == 0 || out.pointCount == 0) return false;
    out.valid = true;
    return true;
}

// 回调参数：globalFirstSample、本切片点数、各通道只读 int16 指针（按 wantedChs 顺序）
using BlockSliceCallback = std::function<void(quint64 globalFirstSample,
                                              int sliceCount,
                                              const qint16 *const *chPtrs)>;

#ifdef Q_OS_WIN
class WinOverlappedFile
{
public:
    WinOverlappedFile() = default;
    ~WinOverlappedFile() { close(); }

    WinOverlappedFile(const WinOverlappedFile &) = delete;
    WinOverlappedFile &operator=(const WinOverlappedFile &) = delete;

    bool open(const QString &filePath)
    {
        close();
        const QString native = QDir::toNativeSeparators(filePath);
        m_handle = CreateFileW(
            reinterpret_cast<const wchar_t *>(native.utf16()),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (m_handle == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER li{};
        if (!GetFileSizeEx(m_handle, &li) || li.QuadPart < kSegmentHeaderBytes) {
            close();
            return false;
        }
        m_fileSize = quint64(li.QuadPart);
        return true;
    }

    void close()
    {
        if (m_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(m_handle);
            m_handle = INVALID_HANDLE_VALUE;
        }
        m_fileSize = 0;
    }

    HANDLE handle() const { return m_handle; }
    quint64 fileSize() const { return m_fileSize; }

    struct Slot {
        OVERLAPPED ov{};
        HANDLE hEvent = nullptr;
        bool pending = false;
        DWORD bytesRead = 0;

        bool init()
        {
            hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            return hEvent != nullptr;
        }
        void destroy(HANDLE hFile)
        {
            if (pending && hFile != INVALID_HANDLE_VALUE) {
                CancelIoEx(hFile, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(hFile, &ov, &dummy, TRUE);
                pending = false;
            }
            if (hEvent) {
                CloseHandle(hEvent);
                hEvent = nullptr;
            }
        }
    };

    bool submitRead(Slot &slot, quint64 offset, void *dst, DWORD len) const
    {
        slot.pending = false;
        slot.bytesRead = 0;
        if (len == 0 || offset >= m_fileSize) return true;
        const DWORD clamped = DWORD(std::min<quint64>(len, m_fileSize - offset));
        ResetEvent(slot.hEvent);
        std::memset(&slot.ov, 0, sizeof(slot.ov));
        slot.ov.Offset = DWORD(offset & 0xFFFFFFFFULL);
        slot.ov.OffsetHigh = DWORD(offset >> 32);
        slot.ov.hEvent = slot.hEvent;
        DWORD got = 0;
        if (ReadFile(m_handle, dst, clamped, &got, &slot.ov)) {
            slot.bytesRead = got;
            return true;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            slot.pending = true;
            return true;
        }
        if (err == ERROR_HANDLE_EOF) {
            slot.bytesRead = 0;
            return true;
        }
        return false;
    }

    bool waitSlot(Slot &slot, const std::atomic_bool *cancel) const
    {
        if (!slot.pending) return true;
        for (;;) {
            const DWORD w = WaitForSingleObject(slot.hEvent, 50);
            if (w == WAIT_OBJECT_0) {
                DWORD got = 0;
                const BOOL ok = GetOverlappedResult(m_handle, &slot.ov, &got, FALSE);
                slot.pending = false;
                if (ok) {
                    slot.bytesRead = got;
                    return true;
                }
                const DWORD err = GetLastError();
                slot.bytesRead = 0;
                return (err == ERROR_HANDLE_EOF);
            }
            if (w == WAIT_TIMEOUT) {
                if (isCancelled(cancel)) {
                    CancelIoEx(m_handle, &slot.ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(m_handle, &slot.ov, &dummy, TRUE);
                    slot.pending = false;
                    slot.bytesRead = 0;
                    return false;
                }
                continue;
            }
            CancelIoEx(m_handle, &slot.ov);
            DWORD dummy = 0;
            GetOverlappedResult(m_handle, &slot.ov, &dummy, TRUE);
            slot.pending = false;
            slot.bytesRead = 0;
            return false;
        }
    }

    bool readSyncAt(Slot &slot, quint64 offset, void *dst, DWORD len,
                    const std::atomic_bool *cancel, DWORD &outGot) const
    {
        outGot = 0;
        if (!submitRead(slot, offset, dst, len)) return false;
        if (!waitSlot(slot, cancel)) return false;
        outGot = slot.bytesRead;
        return true;
    }

private:
    HANDLE m_handle = INVALID_HANDLE_VALUE;
    quint64 m_fileSize = 0;
};
#endif

// 对单个内存完整块 payload，按 activeSpans 裁剪后逐切片送入解码回调
void feedBlockIntersectingSpans(
    quint64 segFirstPoint,
    quint32 segPos,
    quint32 usableCount,
    quint32 blkPoints,
    const quint8 *payload,
    const int *wantedSlots,
    int wantedCount,
    const QVector<ActiveSpan> &spans,
    int &spanCursor,
    const BlockSliceCallback &cb)
{
    const quint32 blkEnd = segPos + usableCount;
    while (spanCursor < spans.size() && spans.at(spanCursor).end <= segPos)
        ++spanCursor;
    int idx = spanCursor;
    const qint16 *ptrs[8];
    while (idx < spans.size() && spans.at(idx).start < blkEnd) {
        const quint32 ovStart = qMax(segPos, spans.at(idx).start);
        const quint32 ovEnd = qMin(blkEnd, spans.at(idx).end);
        if (ovStart < ovEnd) {
            const quint32 relStart = ovStart - segPos;
            const int sliceCnt = int(ovEnd - ovStart);
            for (int w = 0; w < wantedCount; ++w) {
                const int slot = wantedSlots[w];
                if (slot >= 0) {
                    const quint64 chByteOff = quint64(slot) * quint64(blkPoints) * 2ULL
                                            + quint64(relStart) * 2ULL;
                    ptrs[w] = reinterpret_cast<const qint16 *>(payload + chByteOff);
                } else {
                    ptrs[w] = nullptr;
                }
            }
            cb(segFirstPoint + quint64(ovStart), sliceCnt, ptrs);
        }
        if (spans.at(idx).end <= blkEnd) {
            ++idx;
            spanCursor = idx;
        } else {
            break;
        }
    }
}

struct SegmentReadScratch {
    std::vector<quint8> denseBuf[2];
    std::vector<quint8> carry;
    std::vector<qint16> chBuf[8];
};

bool streamSegmentActiveSpans(
    const SmbReplaySegment &seg,
    const int *wantedChs,
    int wantedCount,
    const QVector<ActiveSpan> &spans,
    bool isNet,
    SegmentReadScratch &scratch,
    const std::atomic_bool *cancel,
    std::atomic<quint64> &bytesReadAcc,
    const BlockSliceCallback &cb)
{
    if (spans.isEmpty() || seg.pointCount == 0 || wantedCount <= 0)
        return true;

    quint64 activePts = 0;
    for (int i = 0; i < spans.size(); ++i)
        activePts += quint64(spans.at(i).end - spans.at(i).start);
    if (activePts == 0) return true;
    const quint32 lastNeededPt = spans.last().end;
    const double activeRatio = double(activePts) / double(qMax<quint32>(1u, seg.pointCount));

#ifdef Q_OS_WIN
    WinOverlappedFile wf;
    if (!wf.open(seg.filePath))
        return false;

    WinOverlappedFile::Slot ioSlots[8];
    const int numSlots = qMax(2, wantedCount);
    for (int i = 0; i < numSlots; ++i) {
        if (!ioSlots[i].init()) {
            for (int j = 0; j < i; ++j) ioSlots[j].destroy(wf.handle());
            return false;
        }
    }
    struct SlotGuard {
        HANDLE h;
        WinOverlappedFile::Slot *s;
        int n;
        ~SlotGuard()
        {
            for (int i = 0; i < n; ++i) s[i].destroy(h);
        }
    } guard{wf.handle(), ioSlots, numSlots};

    quint8 hdrBytes[kSegmentHeaderBytes];
    DWORD hdrGot = 0;
    if (!wf.readSyncAt(ioSlots[0], 0, hdrBytes, kSegmentHeaderBytes, cancel, hdrGot) ||
        hdrGot != kSegmentHeaderBytes)
        return false;
    bytesReadAcc.fetch_add(hdrGot, std::memory_order_relaxed);

    SegmentReadHeader hdr;
    if (!parseSegHeader(hdrBytes, wf.fileSize(), hdr))
        return false;

    int wantedSlots[8];
    int validWantedCount = 0;
    for (int w = 0; w < wantedCount; ++w) {
        const int ch = wantedChs[w];
        wantedSlots[w] = (ch >= 0 && ch < 32) ? hdr.chSlot[ch] : -1;
        if (wantedSlots[w] >= 0) ++validWantedCount;
    }
    if (validWantedCount == 0) return true;

    // 决定是否使用稀疏/窄通道直读：
    // 1) 活跃占比 < 35%，跳过空闲块能大幅降 I/O
    // 2) 所需通道数远小于文件通道数（例如 32 通道里只解 1 路 UART）且文件 >= 512 KiB
    bool useSparseMode = (activeRatio < 0.35) ||
                         (quint32(validWantedCount * 2) < hdr.fileChCount && hdr.fileSize >= 524288ULL);

    quint64 fileOff = hdr.headerLen;
    quint32 segPos = 0;
    int spanCursor = 0;
    const quint32 segMaxPts = qMin(seg.pointCount, hdr.pointCount);

    // ---- Mode B: 稀疏 / 窄通道并发 OVERLAPPED 直读 ----
    if (useSparseMode) {
        while (segPos < segMaxPts && segPos < lastNeededPt && fileOff + 4ULL <= hdr.fileSize) {
            if (isCancelled(cancel)) return false;
            maybeYieldForInteractiveReplay(isNet, cancel);

            quint8 cntRaw[4];
            DWORD gotCnt = 0;
            if (!wf.readSyncAt(ioSlots[0], fileOff, cntRaw, 4, cancel, gotCnt) || gotCnt != 4)
                break;
            bytesReadAcc.fetch_add(4ULL, std::memory_order_relaxed);

            const quint32 blkPoints = qFromLittleEndian<quint32>(cntRaw);
            if (blkPoints == 0 || blkPoints > kMaxBlockPoints) break;
            const quint64 blkPayloadBytes = quint64(blkPoints) * quint64(hdr.fileChCount) * 2ULL;
            const quint64 blkDataOff = fileOff + 4ULL;
            if (blkDataOff + blkPayloadBytes > hdr.fileSize) break;

            // 保护机制：若单个块太小（< 128 KiB）且活跃度 >= 15%，立即无缝切回 Mode A 顺序双缓冲避免寻道风暴
            if (blkPayloadBytes < 131072ULL && activeRatio >= 0.15) {
                useSparseMode = false;
                break;
            }

            const quint32 usable = quint32(qMin<quint64>(blkPoints, segMaxPts - segPos));
            const quint32 blkEnd = segPos + usable;

            while (spanCursor < spans.size() && spans.at(spanCursor).end <= segPos)
                ++spanCursor;

            int idx = spanCursor;
            while (idx < spans.size() && spans.at(idx).start < blkEnd) {
                const quint32 ovStart = qMax(segPos, spans.at(idx).start);
                const quint32 ovEnd = qMin(blkEnd, spans.at(idx).end);
                if (ovStart < ovEnd) {
                    const quint32 relStart = ovStart - segPos;
                    const quint32 slicePts = ovEnd - ovStart;
                    const DWORD sliceBytes = DWORD(slicePts * 2u);

                    // 并发提交所有所需通道切片的 OVERLAPPED ReadFile（零无用通道 I/O）
                    for (int w = 0; w < wantedCount; ++w) {
                        const int fslot = wantedSlots[w];
                        if (fslot < 0) continue;
                        if (scratch.chBuf[w].size() < slicePts)
                            scratch.chBuf[w].resize(slicePts);
                        const quint64 chOff = blkDataOff
                            + (quint64(fslot) * quint64(blkPoints) + quint64(relStart)) * 2ULL;
                        if (!wf.submitRead(ioSlots[w], chOff, scratch.chBuf[w].data(), sliceBytes))
                            return false;
                    }

                    const qint16 *ptrs[8];
                    for (int w = 0; w < wantedCount; ++w) {
                        if (wantedSlots[w] < 0) {
                            ptrs[w] = nullptr;
                            continue;
                        }
                        if (!wf.waitSlot(ioSlots[w], cancel))
                            return false;
                        bytesReadAcc.fetch_add(ioSlots[w].bytesRead, std::memory_order_relaxed);
                        if (ioSlots[w].bytesRead < sliceBytes)
                            return true;
                        ptrs[w] = scratch.chBuf[w].data();
                    }

                    cb(seg.firstPoint + quint64(ovStart), int(slicePts), ptrs);
                }
                if (spans.at(idx).end <= blkEnd) {
                    ++idx;
                    spanCursor = idx;
                } else {
                    break;
                }
            }

            fileOff = blkDataOff + blkPayloadBytes;
            segPos += usable;
        }
        if (useSparseMode)
            return !isCancelled(cancel);
    }

    // ---- Mode A: 2×4 MiB Win32 OVERLAPPED 双缓冲流水顺序读 ----
    if (scratch.denseBuf[0].size() < kDenseChunkBytes)
        scratch.denseBuf[0].resize(kDenseChunkBytes);
    if (scratch.denseBuf[1].size() < kDenseChunkBytes)
        scratch.denseBuf[1].resize(kDenseChunkBytes);
    scratch.carry.clear();

    quint64 nextReadOff = fileOff;
    int cur = 0;
    if (!wf.submitRead(ioSlots[cur], nextReadOff, scratch.denseBuf[cur].data(), kDenseChunkBytes))
        return false;
    nextReadOff += std::min<quint64>(kDenseChunkBytes, hdr.fileSize > nextReadOff ? hdr.fileSize - nextReadOff : 0ULL);

    while (segPos < segMaxPts && segPos < lastNeededPt) {
        if (isCancelled(cancel)) return false;
        if (!wf.waitSlot(ioSlots[cur], cancel)) return false;
        const DWORD curLen = ioSlots[cur].bytesRead;
        if (curLen == 0) break;
        bytesReadAcc.fetch_add(curLen, std::memory_order_relaxed);

        // 立刻异步预提交下一块 4 MiB 读取，实现磁盘/SMB I/O 与 CPU 解码真正重叠！
        const int nxt = 1 - cur;
        bool hasNext = false;
        if (nextReadOff < hdr.fileSize && !isCancelled(cancel)) {
            maybeYieldForInteractiveReplay(isNet, cancel);
            if (!wf.submitRead(ioSlots[nxt], nextReadOff, scratch.denseBuf[nxt].data(), kDenseChunkBytes))
                return false;
            nextReadOff += std::min<quint64>(kDenseChunkBytes, hdr.fileSize - nextReadOff);
            hasNext = true;
        }

        const quint8 *curPtr = scratch.denseBuf[cur].data();
        quint64 curOff = 0;

        while (curOff < curLen && segPos < segMaxPts && segPos < lastNeededPt) {
            if (isCancelled(cancel)) return false;

            if (scratch.carry.empty()) {
                const quint64 avail = curLen - curOff;
                if (avail < 4ULL) {
                    scratch.carry.insert(scratch.carry.end(), curPtr + curOff, curPtr + curLen);
                    curOff = curLen;
                    break;
                }
                const quint32 blkPoints = qFromLittleEndian<quint32>(curPtr + curOff);
                if (blkPoints == 0 || blkPoints > kMaxBlockPoints) {
                    segPos = segMaxPts;
                    break;
                }
                const quint64 blkBytes = 4ULL + quint64(blkPoints) * quint64(hdr.fileChCount) * 2ULL;
                if (avail >= blkBytes) {
                    const quint32 usable = quint32(qMin<quint64>(blkPoints, segMaxPts - segPos));
                    feedBlockIntersectingSpans(seg.firstPoint, segPos, usable, blkPoints,
                                               curPtr + curOff + 4ULL, wantedSlots, wantedCount,
                                               spans, spanCursor, cb);
                    curOff += blkBytes;
                    segPos += usable;
                } else {
                    scratch.carry.reserve(size_t(blkBytes));
                    scratch.carry.insert(scratch.carry.end(), curPtr + curOff, curPtr + curLen);
                    curOff = curLen;
                }
            } else {
                if (scratch.carry.size() < 4u) {
                    const quint64 need = 4ULL - scratch.carry.size();
                    const quint64 take = std::min<quint64>(need, curLen - curOff);
                    scratch.carry.insert(scratch.carry.end(), curPtr + curOff, curPtr + curOff + take);
                    curOff += take;
                    if (scratch.carry.size() < 4u) break;
                }
                const quint32 blkPoints = qFromLittleEndian<quint32>(scratch.carry.data());
                if (blkPoints == 0 || blkPoints > kMaxBlockPoints) {
                    segPos = segMaxPts;
                    break;
                }
                const quint64 blkBytes = 4ULL + quint64(blkPoints) * quint64(hdr.fileChCount) * 2ULL;
                const quint64 need = (blkBytes > scratch.carry.size()) ? (blkBytes - scratch.carry.size()) : 0ULL;
                const quint64 take = std::min<quint64>(need, curLen - curOff);
                if (take > 0) {
                    scratch.carry.insert(scratch.carry.end(), curPtr + curOff, curPtr + curOff + take);
                    curOff += take;
                }
                if (scratch.carry.size() >= blkBytes) {
                    const quint32 usable = quint32(qMin<quint64>(blkPoints, segMaxPts - segPos));
                    feedBlockIntersectingSpans(seg.firstPoint, segPos, usable, blkPoints,
                                               scratch.carry.data() + 4u, wantedSlots, wantedCount,
                                               spans, spanCursor, cb);
                    scratch.carry.clear();
                    segPos += usable;
                }
            }
        }

        if (!hasNext) break;
        cur = nxt;
    }

    return !isCancelled(cancel);
#else
    QFile f(seg.filePath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    quint8 hdrBytes[kSegmentHeaderBytes];
    if (f.read(reinterpret_cast<char *>(hdrBytes), kSegmentHeaderBytes) != kSegmentHeaderBytes)
        return false;
    bytesReadAcc.fetch_add(kSegmentHeaderBytes, std::memory_order_relaxed);
    SegmentReadHeader hdr;
    if (!parseSegHeader(hdrBytes, quint64(f.size()), hdr)) return false;

    int wantedSlots[8];
    for (int w = 0; w < wantedCount; ++w) {
        const int ch = wantedChs[w];
        wantedSlots[w] = (ch >= 0 && ch < 32) ? hdr.chSlot[ch] : -1;
    }

    quint32 segPos = 0;
    int spanCursor = 0;
    const quint32 segMaxPts = qMin(seg.pointCount, hdr.pointCount);
    while (segPos < segMaxPts && segPos < lastNeededPt && !f.atEnd()) {
        if (isCancelled(cancel)) return false;
        maybeYieldForInteractiveReplay(isNet, cancel);
        quint8 cntRaw[4];
        if (f.read(reinterpret_cast<char *>(cntRaw), 4) != 4) break;
        const quint32 blkPoints = qFromLittleEndian<quint32>(cntRaw);
        if (blkPoints == 0 || blkPoints > kMaxBlockPoints) break;
        const quint64 blkBytes = quint64(blkPoints) * quint64(hdr.fileChCount) * 2ULL;
        const quint32 usable = quint32(qMin<quint64>(blkPoints, segMaxPts - segPos));
        const quint32 blkEnd = segPos + usable;
        while (spanCursor < spans.size() && spans.at(spanCursor).end <= segPos) ++spanCursor;
        if (spanCursor >= spans.size() || spans.at(spanCursor).start >= blkEnd) {
            if (!f.seek(f.pos() + qint64(blkBytes))) break;
        } else {
            if (scratch.carry.size() < blkBytes) scratch.carry.resize(size_t(blkBytes));
            if (f.read(reinterpret_cast<char *>(scratch.carry.data()), qint64(blkBytes)) != qint64(blkBytes))
                break;
            bytesReadAcc.fetch_add(blkBytes + 4ULL, std::memory_order_relaxed);
            feedBlockIntersectingSpans(seg.firstPoint, segPos, usable, blkPoints,
                                       scratch.carry.data(), wantedSlots, wantedCount,
                                       spans, spanCursor, cb);
        }
        segPos += usable;
    }
    return !isCancelled(cancel);
#endif
}

// 仅窥视段首最多 maxPts 样点的指定通道（用于本地盘跨段并行寻找安全空闲切点）
bool peekSegmentHeadChannels(
    const SmbReplaySegment &seg,
    const int *wantedChs,
    int wantedCount,
    quint32 maxPts,
    std::vector<qint16> outChs[4],
    quint32 &outGotPts)
{
    outGotPts = 0;
    for (int w = 0; w < wantedCount; ++w) outChs[w].clear();
    if (seg.pointCount == 0 || maxPts == 0) return false;

    QFile f(seg.filePath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    quint8 hdrBytes[kSegmentHeaderBytes];
    if (f.read(reinterpret_cast<char *>(hdrBytes), kSegmentHeaderBytes) != kSegmentHeaderBytes)
        return false;
    SegmentReadHeader hdr;
    if (!parseSegHeader(hdrBytes, quint64(f.size()), hdr)) return false;

    int wantedSlots[4] = {-1, -1, -1, -1};
    for (int w = 0; w < wantedCount; ++w) {
        const int ch = wantedChs[w];
        wantedSlots[w] = (ch >= 0 && ch < 32) ? hdr.chSlot[ch] : -1;
        outChs[w].reserve(qMin(maxPts, seg.pointCount));
    }

    const quint32 target = qMin(maxPts, qMin(seg.pointCount, hdr.pointCount));
    quint64 fileOff = hdr.headerLen;
    while (outGotPts < target && fileOff + 4ULL <= hdr.fileSize) {
        if (!f.seek(qint64(fileOff))) break;
        quint8 cntRaw[4];
        if (f.read(reinterpret_cast<char *>(cntRaw), 4) != 4) break;
        const quint32 blkPoints = qFromLittleEndian<quint32>(cntRaw);
        if (blkPoints == 0 || blkPoints > kMaxBlockPoints) break;
        const quint64 blkDataOff = fileOff + 4ULL;
        const quint64 blkPayloadBytes = quint64(blkPoints) * quint64(hdr.fileChCount) * 2ULL;
        if (blkDataOff + blkPayloadBytes > hdr.fileSize) break;

        const quint32 take = qMin(blkPoints, target - outGotPts);
        for (int w = 0; w < wantedCount; ++w) {
            if (wantedSlots[w] < 0) continue;
            const quint64 chOff = blkDataOff + quint64(wantedSlots[w]) * quint64(blkPoints) * 2ULL;
            if (!f.seek(qint64(chOff))) return false;
            const size_t oldSz = outChs[w].size();
            outChs[w].resize(oldSz + take);
            if (f.read(reinterpret_cast<char *>(outChs[w].data() + oldSz), qint64(take) * 2LL)
                != qint64(take) * 2LL)
                return false;
        }
        outGotPts += take;
        fileOff = blkDataOff + blkPayloadBytes;
    }
    return outGotPts > 0;
}

// ============================================================================
// 分片溢出安全缓冲（内存 <= kMaxShardRamItems，超出自动暂存本地临时盘，避免百 GB OOM）
// ============================================================================
template <typename T>
class SpillablePodBuffer
{
public:
    explicit SpillablePodBuffer(const char *tag) : m_tag(tag) {}
    ~SpillablePodBuffer()
    {
        if (m_diskStream) {
            const QString path = m_diskStream->filePath();
            m_diskStream->closeAll();
            m_diskStream.reset();
            if (!path.isEmpty()) QFile::remove(path);
        }
    }

    bool append(const T *data, size_t n)
    {
        if (!data || n == 0) return true;
        if (!m_diskStream && m_ram.size() + n <= kMaxShardRamItems) {
            m_ram.insert(m_ram.end(), data, data + n);
            m_total += quint64(n);
            return true;
        }
        if (!m_diskStream) {
            m_diskStream.reset(new PagedPodStream(quint32(sizeof(T))));
            const QString tmpPath = QDir(ProtocolDecodeCache::cacheDirectory())
                .filePath(QStringLiteral("%1.shardtmp").arg(makeEphemeralKey(m_tag)));
            if (!m_diskStream->openForWrite(tmpPath)) {
                m_diskStream.reset();
                // 磁盘不可写时退回 RAM
                m_ram.insert(m_ram.end(), data, data + n);
                m_total += quint64(n);
                return true;
            }
            if (!m_ram.empty()) {
                m_diskStream->appendBatch(m_ram.data(), quint64(m_ram.size()));
                std::vector<T>().swap(m_ram);
            }
        }
        if (!m_diskStream->appendBatch(data, quint64(n)))
            return false;
        m_total += quint64(n);
        return true;
    }

    void finishWrite()
    {
        if (m_diskStream) m_diskStream->closeWriter();
    }

    quint64 count() const { return m_total; }
    bool isSpilled() const { return m_diskStream != nullptr; }
    const std::vector<T> &ramData() const { return m_ram; }

    template <typename Fn>
    void forEachChunk(Fn &&fn) const
    {
        if (!m_diskStream) {
            if (!m_ram.empty()) fn(m_ram.data(), quint64(m_ram.size()));
            return;
        }
        std::vector<T> buf(8192);
        quint64 off = 0;
        while (off < m_total) {
            const quint64 want = std::min<quint64>(buf.size(), m_total - off);
            const quint64 got = m_diskStream->readRange(off, want, buf.data());
            if (got == 0) break;
            fn(buf.data(), got);
            off += got;
        }
    }

private:
    const char *m_tag = "pod";
    std::vector<T> m_ram;
    std::unique_ptr<PagedPodStream> m_diskStream;
    quint64 m_total = 0;
};

// ============================================================================
// 在线串口流式分包器（与 SerialDecoder::buildPackets 100% 比特精确一致，支持 RS-422 双工保序）
// ============================================================================
class OnlineSerialPacketizer
{
public:
    void begin(const SerialDecoderConfig &cfg, double sampleRate, SerialDecodeStore *store)
    {
        m_store = store;
        const double charBits = 1.0 + qBound(5, cfg.dataBits, 9)
                              + (cfg.parity != SerialParity::None ? 1.0 : 0.0)
                              + qMax(1.0, cfg.stopBits);
        const double charMs = charBits * 1000.0 / double(qMax(300, cfg.baudRate));
        const double maxGapMs = qMax(0.05, cfg.packetGapChars * charMs);
        m_maxGapSamples = maxGapMs * (sampleRate > 0.0 ? sampleRate : 1000000.0) / 1000.0;
        m_hasActive[0] = m_hasActive[1] = false;
        m_globalFrameIdx = 0;
        m_pendingClosed.clear();
        m_emitBatch.clear();
        m_emitBatch.reserve(1024);
    }

    void feedFrames(const CompactSerialFrame *frames, quint64 count)
    {
        for (quint64 i = 0; i < count; ++i) {
            const CompactSerialFrame &f = frames[i];
            const quint64 fIdx = m_globalFrameIdx++;
            const int b = (f.busId == 1) ? 1 : 0;
            const quint64 fEnd = f.endSample();

            bool startNew = !m_hasActive[b];
            if (!startNew) {
                const bool gapExceeded = (f.startSample > m_active[b].endSample) &&
                    (double(f.startSample - m_active[b].endSample) > m_maxGapSamples);
                if (gapExceeded || m_active[b].frameCount >= 4096u)
                    startNew = true;
            }
            if (startNew) {
                if (m_hasActive[b])
                    closeBusPacket(b);
                CompactSerialPacket pkt;
                pkt.startSample = f.startSample;
                pkt.endSample = fEnd;
                pkt.firstFrameIdx = fIdx;
                pkt.frameCount = 1u;
                pkt.errorCount = f.hasError() ? 1u : 0u;
                pkt.busId = quint8(b);
                pkt.flags = f.hasError() ? 0x01u : 0x00u;
                m_active[b] = pkt;
                m_hasActive[b] = true;
            } else {
                m_active[b].endSample = qMax(m_active[b].endSample, fEnd);
                m_active[b].frameCount += 1u;
                if (f.hasError()) {
                    m_active[b].errorCount += 1u;
                    m_active[b].flags |= 0x01u;
                }
            }
        }
        flushReadyPackets(false);
    }

    void finish()
    {
        if (m_hasActive[0]) closeBusPacket(0);
        if (m_hasActive[1]) closeBusPacket(1);
        flushReadyPackets(true);
        if (m_store && !m_emitBatch.empty()) {
            m_store->appendPackets(m_emitBatch.data(), quint64(m_emitBatch.size()));
            m_emitBatch.clear();
        }
    }

private:
    static bool pktEarlier(const CompactSerialPacket &a, const CompactSerialPacket &b)
    {
        if (a.startSample != b.startSample) return a.startSample < b.startSample;
        return a.busId < b.busId;
    }

    void closeBusPacket(int b)
    {
        m_pendingClosed.push_back(m_active[b]);
        m_hasActive[b] = false;
    }

    void flushReadyPackets(bool flushAll)
    {
        if (m_pendingClosed.empty()) return;
        std::sort(m_pendingClosed.begin(), m_pendingClosed.end(), pktEarlier);

        while (!m_pendingClosed.empty()) {
            const CompactSerialPacket &front = m_pendingClosed.front();
            if (!flushAll) {
                bool blocked = false;
                for (int b = 0; b < 2; ++b) {
                    if (m_hasActive[b] && pktEarlier(m_active[b], front)) {
                        blocked = true;
                        break;
                    }
                }
                if (blocked) break;
            }
            m_emitBatch.push_back(front);
            m_pendingClosed.erase(m_pendingClosed.begin());
            if (m_emitBatch.size() >= 1024u) {
                if (m_store)
                    m_store->appendPackets(m_emitBatch.data(), quint64(m_emitBatch.size()));
                m_emitBatch.clear();
            }
        }
        if (flushAll && m_store && !m_emitBatch.empty()) {
            m_store->appendPackets(m_emitBatch.data(), quint64(m_emitBatch.size()));
            m_emitBatch.clear();
        }
    }

    SerialDecodeStore *m_store = nullptr;
    double m_maxGapSamples = 100.0;
    bool m_hasActive[2]{false, false};
    CompactSerialPacket m_active[2]{};
    quint64 m_globalFrameIdx = 0;
    std::vector<CompactSerialPacket> m_pendingClosed;
    std::vector<CompactSerialPacket> m_emitBatch;
};

// ============================================================================
// 分片描述符（支持跨段无损切分）
// ============================================================================
struct ShardSlice {
    int segIdx = 0;
    quint32 localStart = 0;
    quint32 localEnd   = 0;
    QVector<ActiveSpan> spans;
};

struct DecodeShard {
    int shardId = 0;
    quint64 startGlobalSample = 0;
    int initialSteadySclk = 0; // SPI 起始稳态 SCLK
    int initialSteadyCs   = 1; // SPI 起始稳态 CS
    bool skipToStart = false;
    QVector<ShardSlice> slices;
    quint64 totalSpanSamples = 0;
    quint64 skippedSamples = 0;
};

// 将结果从 store 物化回旧 QVector（仅当总项数 <= kMaterializeLimit 时执行，保证 100% 单元测试兼容）
void materializeSerialLegacyVectors(SerialDecodeResult &res, const SerialDecoderConfig &cfg)
{
    if (!res.store) return;
    const quint64 nF = res.store->frameCount();
    const quint64 nP = res.store->packetCount();
    if (nF > kMaterializeLimit || nP > kMaterializeLimit) return;

    res.frames.resize(int(nF));
    std::vector<CompactSerialFrame> fBuf(size_t(qMin<quint64>(nF, 8192ULL)));
    quint64 fOff = 0;
    while (fOff < nF) {
        const quint64 want = qMin<quint64>(fBuf.size(), nF - fOff);
        const quint64 got = res.store->readFrames(fOff, want, fBuf.data());
        if (got == 0) break;
        for (quint64 i = 0; i < got; ++i) {
            const CompactSerialFrame &cf = fBuf[size_t(i)];
            SerialDecodedFrame &df = res.frames[int(fOff + i)];
            df.busId = int(cf.busId);
            df.startSample = cf.startSample;
            df.endSample = cf.endSample();
            df.startTimeMs = res.store->sampleToMs(cf.startSample);
            df.endTimeMs = res.store->sampleToMs(cf.endSample());
            df.value = cf.value;
            df.parityError = cf.parityError();
            df.framingError = cf.framingError();
            df.isBreak = cf.isBreak();
        }
        fOff += got;
    }

    res.packets.resize(int(nP));
    for (quint64 i = 0; i < nP; ++i) {
        SerialDecodedPacket pkt = res.packetHeaderAt(i);
        pkt.hexText = res.store->formatPacketHex(i, 4096);
        pkt.asciiText = res.store->formatPacketAscii(i, 4096);
        res.packets[int(i)] = std::move(pkt);
    }
    Q_UNUSED(cfg);
}

void materializeSpiLegacyVectors(SpiDecodeResult &res)
{
    if (!res.store) return;
    const quint64 nW = res.store->wordCount();
    const quint64 nT = res.store->transactionCount();
    if (nW > kMaterializeLimit || nT > kMaterializeLimit) return;

    res.words.resize(int(nW));
    std::vector<CompactSpiWord> wBuf(size_t(qMin<quint64>(nW, 8192ULL)));
    quint64 wOff = 0;
    while (wOff < nW) {
        const quint64 want = qMin<quint64>(wBuf.size(), nW - wOff);
        const quint64 got = res.store->readWords(wOff, want, wBuf.data());
        if (got == 0) break;
        for (quint64 i = 0; i < got; ++i) {
            const CompactSpiWord &cw = wBuf[size_t(i)];
            SpiDecodedWord &dw = res.words[int(wOff + i)];
            dw.transactionId = int(cw.transactionId);
            dw.startSample = cw.startSample;
            dw.endSample = cw.endSample();
            dw.startTimeMs = res.store->sampleToMs(cw.startSample);
            dw.endTimeMs = res.store->sampleToMs(cw.endSample());
            dw.hasMosi = cw.hasMosi();
            dw.mosiValue = cw.mosiValue;
            dw.hasMiso = cw.hasMiso();
            dw.misoValue = cw.misoValue;
            dw.bitCount = int(cw.bitCount);
            dw.incompleteWord = cw.incompleteWord();
            dw.clkGlitchWarning = cw.clkGlitchWarning();
        }
        wOff += got;
    }

    res.transactions.resize(int(nT));
    for (quint64 i = 0; i < nT; ++i) {
        SpiDecodedTransaction tx = res.transactionHeaderAt(i);
        const int maxW = qMax(1, tx.wordCount);
        if (res.store->hasMosi()) {
            tx.mosiHexText = res.store->formatTxHex(i, true, maxW);
            tx.mosiAsciiText = res.store->formatTxAscii(i, true, maxW);
        }
        if (res.store->hasMiso()) {
            tx.misoHexText = res.store->formatTxHex(i, false, maxW);
            tx.misoAsciiText = res.store->formatTxAscii(i, false, maxW);
        }
        res.transactions[int(i)] = std::move(tx);
    }
}

QString formatSummaryString(double elapsedMs,
                            quint64 totalSamples,
                            quint64 skippedSamples,
                            bool partial,
                            bool cacheHit,
                            int workerCount)
{
    const double skipPct = (totalSamples > 0)
        ? (100.0 * double(skippedSamples) / double(totalSamples)) : 0.0;
    if (cacheHit) {
        return QStringLiteral("已命中本地解码缓存（0 ms 秒开）");
    }
    QStringList parts;
    if (partial)
        parts << QStringLiteral("已中止（保留部分结果）");
    if (elapsedMs >= 1000.0)
        parts << QStringLiteral("耗时 %1 s").arg(elapsedMs / 1000.0, 0, 'f', 2);
    else
        parts << QStringLiteral("耗时 %1 ms").arg(elapsedMs, 0, 'f', 1);
    if (skipPct >= 1.0)
        parts << QStringLiteral("空闲剪枝 %1%").arg(skipPct, 0, 'f', 1);
    if (workerCount > 1)
        parts << QStringLiteral("%1 核并行").arg(workerCount);
    return parts.join(QStringLiteral(" · "));
}

} // namespace

// ============================================================================
// 持久化缓存 Key 计算
// ============================================================================
QString computeSerialCacheKey(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling)
{
    QCryptographicHash h(QCryptographicHash::Sha1);
    hashString(h, QStringLiteral("wddec-v2-serial"));
    QString dirNorm = QDir::cleanPath(QDir::fromNativeSeparators(record.info.directory));
    while (dirNorm.endsWith(QLatin1Char('/')) && dirNorm.size() > 3) dirNorm.chop(1);
#ifdef Q_OS_WIN
    dirNorm = dirNorm.toLower();
#endif
    hashString(h, dirNorm);
    hashVal(h, record.info.recordId);
    hashVal(h, record.round);
    hashVal(h, record.totalPoints);
    hashVal(h, record.info.channelMask);
    hashVal(h, record.complete);
    const double sr = record.info.effectiveSampleRateHz();
    hashVal(h, sr);
    const quint32 nSeg = quint32(record.segments.size());
    hashVal(h, nSeg);
    for (int i = 0; i < record.segments.size(); ++i) {
        const auto &seg = record.segments.at(i);
        hashVal(h, seg.index);
        hashVal(h, seg.firstPoint);
        hashVal(h, seg.pointCount);
    }
    // 未正常写入 record.end 的记录也允许安全复用缓存：把末段文件大小与修改时间纳入指纹，文件未增长即 100% 安全命中
    if (!record.complete && !record.segments.isEmpty()) {
        const QFileInfo lastFi(record.segments.last().filePath);
        const qint64 sz = lastFi.size();
        const qint64 mt = lastFi.lastModified().toMSecsSinceEpoch();
        hashVal(h, sz);
        hashVal(h, mt);
    }
    // 全部影响解码结果的参数（刻意不含 radix / showBusOverlay / showDiffTrace / showThresholdLine）
    const int proto = int(cfg.protocol);
    hashVal(h, proto);
    hashVal(h, cfg.differential);
    hashVal(h, cfg.chA);
    hashVal(h, cfg.chB);
    const bool hasRx = cfg.hasRxBus();
    hashVal(h, hasRx);
    hashVal(h, cfg.rxChA);
    hashVal(h, cfg.rxChB);
    hashVal(h, cfg.baudRate);
    hashVal(h, cfg.dataBits);
    const int parity = int(cfg.parity);
    hashVal(h, parity);
    hashVal(h, cfg.stopBits);
    const int bitOrder = int(cfg.bitOrder);
    hashVal(h, bitOrder);
    hashVal(h, cfg.thresholdV);
    hashVal(h, cfg.hysteresisV);
    hashVal(h, cfg.invertLogic);
    hashVal(h, cfg.packetGapChars);

    const quint32 reqMask = cfg.requiredChannelMask();
    hashVal(h, reqMask);
    for (int ch = 0; ch < 32; ++ch) {
        if (!(reqMask & (1u << ch))) continue;
        const auto &sc = scaling[size_t(ch)];
        hashVal(h, sc.scale);
        hashVal(h, sc.inverted);
        hashVal(h, sc.grounded);
        hashVal(h, sc.offset);
    }
    return QString::fromLatin1(h.result().toHex());
}

QString computeSpiCacheKey(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling)
{
    QCryptographicHash h(QCryptographicHash::Sha1);
    hashString(h, QStringLiteral("wddec-v2-spi"));
    QString dirNorm = QDir::cleanPath(QDir::fromNativeSeparators(record.info.directory));
    while (dirNorm.endsWith(QLatin1Char('/')) && dirNorm.size() > 3) dirNorm.chop(1);
#ifdef Q_OS_WIN
    dirNorm = dirNorm.toLower();
#endif
    hashString(h, dirNorm);
    hashVal(h, record.info.recordId);
    hashVal(h, record.round);
    hashVal(h, record.totalPoints);
    hashVal(h, record.info.channelMask);
    hashVal(h, record.complete);
    const double sr = record.info.effectiveSampleRateHz();
    hashVal(h, sr);
    const quint32 nSeg = quint32(record.segments.size());
    hashVal(h, nSeg);
    for (int i = 0; i < record.segments.size(); ++i) {
        const auto &seg = record.segments.at(i);
        hashVal(h, seg.index);
        hashVal(h, seg.firstPoint);
        hashVal(h, seg.pointCount);
    }
    if (!record.complete && !record.segments.isEmpty()) {
        const QFileInfo lastFi(record.segments.last().filePath);
        const qint64 sz = lastFi.size();
        const qint64 mt = lastFi.lastModified().toMSecsSinceEpoch();
        hashVal(h, sz);
        hashVal(h, mt);
    }
    // 全部影响解码结果的参数（刻意不含 radix / showBusOverlay / showThresholdLine）
    hashVal(h, cfg.sclkCh);
    hashVal(h, cfg.mosiCh);
    hashVal(h, cfg.misoCh);
    hashVal(h, cfg.csCh);
    hashVal(h, cfg.cpol);
    hashVal(h, cfg.cpha);
    hashVal(h, cfg.wordBits);
    const int bitOrder = int(cfg.bitOrder);
    hashVal(h, bitOrder);
    hashVal(h, cfg.csActiveLow);
    hashVal(h, cfg.idleTimeoutUs);
    const double tSclk = cfg.effectiveSclkThresh();
    const double tMosi = cfg.effectiveMosiThresh();
    const double tMiso = cfg.effectiveMisoThresh();
    const double tCs   = cfg.effectiveCsThresh();
    hashVal(h, tSclk);
    hashVal(h, tMosi);
    hashVal(h, tMiso);
    hashVal(h, tCs);
    hashVal(h, cfg.hysteresisV);

    const quint32 reqMask = cfg.requiredChannelMask();
    hashVal(h, reqMask);
    for (int ch = 0; ch < 32; ++ch) {
        if (!(reqMask & (1u << ch))) continue;
        const auto &sc = scaling[size_t(ch)];
        hashVal(h, sc.scale);
        hashVal(h, sc.inverted);
        hashVal(h, sc.grounded);
        hashVal(h, sc.offset);
    }
    return QString::fromLatin1(h.result().toHex());
}

bool tryOpenCachedSerial(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    SerialDecodeResult &outResult,
    QString *outCacheKey)
{
    const double sr = record.info.effectiveSampleRateHz();
    if (sr <= 0.0 || cfg.baudRate <= 0 || record.segments.isEmpty())
        return false;
    const QString key = computeSerialCacheKey(record, cfg, scaling);
    if (outCacheKey) *outCacheKey = key;
    auto cached = SerialDecodeStore::tryOpenCached(key, -triggerTimeMs);
    if (!cached) return false;

    outResult = SerialDecodeResult{};
    outResult.valid = true;
    outResult.fromDiskCache = true;
    outResult.sampleRate = sr;
    outResult.samplesPerBit = sr / double(cfg.baudRate);
    outResult.store = cached;
    outResult.summaryNote = formatSummaryString(0.0, cached->totalSamples(), cached->skippedIdleSamples(),
                                                false, true, 1);
    materializeSerialLegacyVectors(outResult, cfg);
    return true;
}

bool tryOpenCachedSpi(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    SpiDecodeResult &outResult,
    QString *outCacheKey)
{
    const double sr = record.info.effectiveSampleRateHz();
    if (!cfg.isChannelConfigValid(32) || sr <= 0.0 || record.segments.isEmpty())
        return false;
    const QString key = computeSpiCacheKey(record, cfg, scaling);
    if (outCacheKey) *outCacheKey = key;
    auto cached = SpiDecodeStore::tryOpenCached(key, -triggerTimeMs);
    if (!cached) return false;

    outResult = SpiDecodeResult{};
    outResult.valid = true;
    outResult.fromDiskCache = true;
    outResult.sampleRate = sr;
    outResult.measuredSclkHz = cached->measuredSclkHz();
    outResult.samplesPerSclk = cached->samplesPerSclk();
    outResult.maxWordDurationMs = cached->maxWordDurationMs();
    outResult.store = cached;
    outResult.summaryNote = formatSummaryString(0.0, cached->totalSamples(), cached->skippedIdleSamples(),
                                                false, true, 1);
    materializeSpiLegacyVectors(outResult);
    return true;
}

// ============================================================================
// 串口 / RS-232 / RS-485 / RS-422 全记录引擎
// ============================================================================
SerialDecodeResult decodeSerialRecording(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress,
    const std::function<void(const std::shared_ptr<const SerialDecodeStore> &store)> &onStoreReady,
    bool usePersistentCache,
    bool forceReparse)
{
    SerialDecodeResult res;
    const double sr = record.info.effectiveSampleRateHz();
    if (!cfg.enabled || sr <= 0.0 || cfg.baudRate <= 0 || record.segments.isEmpty())
        return res;

    res.valid = true;
    res.sampleRate = sr;
    res.samplesPerBit = sr / double(cfg.baudRate);
    if (res.samplesPerBit < 2.0) {
        res.summaryNote = QStringLiteral("采样率过低（%1 点/bit），无法可靠解码").arg(res.samplesPerBit, 0, 'f', 2);
        return res;
    }

    const quint32 fileMask = record.info.channelMask;
    if (cfg.chA < 0 || cfg.chA >= 32 || !(fileMask & (1u << cfg.chA))) {
        res.summaryNote = QStringLiteral("记录中未包含通道 CH%1").arg(cfg.chA + 1);
        return res;
    }

    const double baseTimeMs = -triggerTimeMs;
    const bool allowCache = usePersistentCache && !record.segments.isEmpty();
    const QString persistKey = computeSerialCacheKey(record, cfg, scaling);

    // 0) 检查本地持久化 .wddec 缓存（命中 0 ms 秒开，绝不重复解析）
    if (allowCache && !forceReparse) {
        auto cached = SerialDecodeStore::tryOpenCached(persistKey, baseTimeMs);
        if (cached) {
            res.store = cached;
            res.fromDiskCache = true;
            res.summaryNote = formatSummaryString(0.0, cached->totalSamples(), cached->skippedIdleSamples(),
                                                  false, true, 1);
            if (onStoreReady) onStoreReady(cached);
            if (onProgress) {
                SerialDecoder::FullDecodeProgressInfo pi;
                pi.percent = 100;
                pi.scannedSamples = cached->totalSamples();
                pi.totalSamples = cached->totalSamples();
                pi.skippedIdleSamples = cached->skippedIdleSamples();
                pi.decodedItems = cached->frameCount();
                pi.decodedGroups = cached->packetCount();
                pi.etaSeconds = 0.0;
                pi.cacheHit = true;
                pi.stageText = res.summaryNote;
                onProgress(pi);
            }
            materializeSerialLegacyVectors(res, cfg);
            return res;
        }
    }

    QElapsedTimer totalTimer;
    totalTimer.start();

    const bool txDiff = cfg.differential && cfg.chB >= 0 && cfg.chB < 32 && ((fileMask & (1u << cfg.chB)) != 0);
    const bool doRx   = cfg.hasRxBus() && cfg.rxChA >= 0 && cfg.rxChA < 32 && ((fileMask & (1u << cfg.rxChA)) != 0);
    const bool rxDiff = doRx && cfg.differential && cfg.rxChB >= 0 && cfg.rxChB < 32 && ((fileMask & (1u << cfg.rxChB)) != 0);
    const bool isNet  = isNetworkPath(record.segments.first().filePath);

    // 1) .ovw 稀疏预扫
    if (onProgress) {
        SerialDecoder::FullDecodeProgressInfo pi;
        pi.percent = 1;
        pi.totalSamples = record.totalPoints;
        pi.stageText = QStringLiteral("正在分析概览活跃区间...");
        onProgress(pi);
    }
    const QVector<SegmentPlan> plans = buildSerialActivityPlan(record, cfg, scaling, sr, isNet, cancel);
    if (isCancelled(cancel)) {
        res.partial = true;
        res.summaryNote = QStringLiteral("已中止");
        return res;
    }

    quint64 totalRecordSamples = 0;
    quint64 totalActiveSamples = 0;
    quint64 totalSkippedSamples = 0;
    int activeSegCount = 0;
    for (int s = 0; s < record.segments.size(); ++s) {
        totalRecordSamples += record.segments.at(s).pointCount;
        totalActiveSamples += plans.at(s).activeSamples;
        totalSkippedSamples += plans.at(s).skippedSamples;
        if (plans.at(s).activeSamples > 0) ++activeSegCount;
    }

    // 初始化外存流式数据集并立即通知 UI 绑定（支持边解边看）
    const QString storeKey = allowCache ? persistKey : makeEphemeralKey("ser");
    auto store = std::make_shared<SerialDecodeStore>();
    if (!store->beginStreaming(storeKey, sr, baseTimeMs, int(cfg.protocol),
                               cfg.baudRate, cfg.dataBits, int(cfg.parity),
                               cfg.stopBits, cfg.packetGapChars, doRx)) {
        res.summaryNote = QStringLiteral("无法创建协议解码临时存储");
        return res;
    }
    if (onStoreReady) onStoreReady(store);

    // 全部段均为空闲 -> 0 字节读盘秒出结果！
    if (totalActiveSamples == 0) {
        const double elapsed = double(totalTimer.elapsed());
        store->flushProgress(totalRecordSamples, totalSkippedSamples, totalRecordSamples);
        const QString note = formatSummaryString(elapsed, totalRecordSamples, totalSkippedSamples, false, false, 1);
        if (allowCache) store->finalizeAndPersist(note, elapsed);
        else            store->markPartialFinished(note, elapsed);
        res.store = store;
        res.summaryNote = note;
        if (onProgress) {
            SerialDecoder::FullDecodeProgressInfo pi;
            pi.percent = 100;
            pi.scannedSamples = totalRecordSamples;
            pi.totalSamples = totalRecordSamples;
            pi.skippedIdleSamples = totalSkippedSamples;
            pi.etaSeconds = 0.0;
            pi.stageText = note;
            onProgress(pi);
        }
        return res;
    }

    // 组装所需读取通道列表
    int wantedChs[4] = {cfg.chA, -1, -1, -1};
    int wantedCount = 1;
    const int idxTxA = 0;
    int idxTxB = -1, idxRxA = -1, idxRxB = -1;
    if (txDiff) { idxTxB = wantedCount; wantedChs[wantedCount++] = cfg.chB; }
    if (doRx)   { idxRxA = wantedCount; wantedChs[wantedCount++] = cfg.rxChA; }
    if (rxDiff) { idxRxB = wantedCount; wantedChs[wantedCount++] = cfg.rxChB; }

    const double txScaleA = effectiveScale(scaling[size_t(cfg.chA)]);
    const double txOffA   = scaling[size_t(cfg.chA)].offset;
    const double txScaleB = txDiff ? effectiveScale(scaling[size_t(cfg.chB)]) : 0.0;
    const double txOffB   = txDiff ? scaling[size_t(cfg.chB)].offset : 0.0;
    const double rxScaleA = doRx   ? effectiveScale(scaling[size_t(cfg.rxChA)]) : 0.0;
    const double rxOffA   = doRx   ? scaling[size_t(cfg.rxChA)].offset : 0.0;
    const double rxScaleB = rxDiff ? effectiveScale(scaling[size_t(cfg.rxChB)]) : 0.0;
    const double rxOffB   = rxDiff ? scaling[size_t(cfg.rxChB)].offset : 0.0;

    // 2) 切分本地盘多核并行分片（严格保真）
    const int hwThreads = int(std::thread::hardware_concurrency());
    const bool enableParallel = !isNet && activeSegCount >= 2 && totalActiveSamples >= 2000000ULL && hwThreads >= 2;
    const int maxWorkers = enableParallel ? qBound(2, hwThreads - 2, 6) : 1;

    const double halfH = 0.5 * qMax(0.0, cfg.hysteresisV);
    const double vHiThr = cfg.thresholdV + halfH;
    const double vLoThr = cfg.thresholdV - halfH;
    const int hasParity = (cfg.parity != SerialParity::None) ? 1 : 0;
    const double frameBits = 1.0 + qBound(5, cfg.dataBits, 9) + hasParity + qMax(1.0, cfg.stopBits);
    const quint32 minMarkCutRun = quint32(std::ceil(1.5 * frameBits * res.samplesPerBit)) + 8u;

    auto findSerialSegCut = [&](int segIdx, quint32 &outCutOffset) -> bool {
        const SmbReplaySegment &seg = record.segments.at(segIdx);
        const SegmentPlan &pl = plans.at(segIdx);
        const SegmentPlan &prevPl = plans.at(segIdx - 1);
        const quint32 prevPts = record.segments.at(segIdx - 1).pointCount;

        const bool prevIdleAtEnd = prevPl.spans.isEmpty() || prevPl.spans.last().end + 256u <= prevPts;
        const bool curIdleAtStart = pl.spans.isEmpty() || pl.spans.first().start >= 256u;
        if (prevIdleAtEnd || curIdleAtStart) {
            outCutOffset = 0u;
            return true;
        }
        if (minMarkCutRun + 32u >= kPeekMaxSamples || seg.pointCount <= minMarkCutRun + 32u)
            return false;

        std::vector<qint16> head[4];
        quint32 gotPts = 0;
        if (!peekSegmentHeadChannels(seg, wantedChs, wantedCount, kPeekMaxSamples, head, gotPts) ||
            gotPts <= minMarkCutRun + 8u)
            return false;

        quint32 run = 0;
        for (quint32 i = 0; i < gotPts; ++i) {
            double vTx = double(head[idxTxA][i]) * txScaleA + txOffA;
            if (idxTxB >= 0) vTx -= (double(head[idxTxB][i]) * txScaleB + txOffB);
            bool mark = cfg.invertLogic ? (vTx <= vLoThr) : (vTx >= vHiThr);
            if (mark && idxRxA >= 0) {
                double vRx = double(head[idxRxA][i]) * rxScaleA + rxOffA;
                if (idxRxB >= 0) vRx -= (double(head[idxRxB][i]) * rxScaleB + rxOffB);
                mark = cfg.invertLogic ? (vRx <= vLoThr) : (vRx >= vHiThr);
            }
            if (mark) {
                ++run;
                if (run >= minMarkCutRun) {
                    outCutOffset = i - 3u;
                    return true;
                }
            } else {
                run = 0;
            }
        }
        return false;
    };

    QVector<DecodeShard> shards;
    if (!enableParallel) {
        DecodeShard sh;
        sh.shardId = 0;
        sh.skipToStart = false;
        for (int s = 0; s < record.segments.size(); ++s) {
            sh.skippedSamples += plans.at(s).skippedSamples;
            if (plans.at(s).activeSamples == 0) continue;
            ShardSlice sl;
            sl.segIdx = s;
            sl.localStart = 0u;
            sl.localEnd = record.segments.at(s).pointCount;
            sl.spans = plans.at(s).spans;
            sh.slices.append(std::move(sl));
            sh.totalSpanSamples += plans.at(s).activeSamples;
        }
        if (!sh.slices.isEmpty()) shards.append(std::move(sh));
    } else {
        DecodeShard cur;
        cur.shardId = 0;
        cur.skipToStart = false;
        for (int s = 0; s < record.segments.size(); ++s) {
            const SmbReplaySegment &seg = record.segments.at(s);
            const SegmentPlan &pl = plans.at(s);
            if (s > 0 && !cur.slices.isEmpty()) {
                quint32 cutOff = 0;
                if (findSerialSegCut(s, cutOff)) {
                    // 若切点在段内，先将 [0, cutOff) 拼给前一个分片以确保跨段帧完整结帧
                    if (cutOff > 0 && pl.activeSamples > 0) {
                        QVector<ActiveSpan> headSpans = clipSpansToRange(pl.spans, 0u, cutOff);
                        if (!headSpans.isEmpty()) {
                            ShardSlice sl;
                            sl.segIdx = s;
                            sl.localStart = 0u;
                            sl.localEnd = cutOff;
                            sl.spans = std::move(headSpans);
                            for (int i = 0; i < sl.spans.size(); ++i)
                                cur.totalSpanSamples += quint64(sl.spans.at(i).end - sl.spans.at(i).start);
                            cur.slices.append(std::move(sl));
                        }
                    }
                    shards.append(std::move(cur));
                    cur = DecodeShard{};
                    cur.shardId = shards.size();
                    cur.skipToStart = true;
                    cur.startGlobalSample = seg.firstPoint + quint64(cutOff);
                    if (pl.activeSamples > 0 && cutOff < seg.pointCount) {
                        QVector<ActiveSpan> tailSpans = clipSpansToRange(pl.spans, cutOff, seg.pointCount);
                        if (!tailSpans.isEmpty()) {
                            ShardSlice sl;
                            sl.segIdx = s;
                            sl.localStart = cutOff;
                            sl.localEnd = seg.pointCount;
                            sl.spans = std::move(tailSpans);
                            for (int i = 0; i < sl.spans.size(); ++i)
                                cur.totalSpanSamples += quint64(sl.spans.at(i).end - sl.spans.at(i).start);
                            cur.slices.append(std::move(sl));
                        }
                    }
                    cur.skippedSamples += pl.skippedSamples;
                    continue;
                }
            }
            cur.skippedSamples += pl.skippedSamples;
            if (pl.activeSamples > 0) {
                ShardSlice sl;
                sl.segIdx = s;
                sl.localStart = 0u;
                sl.localEnd = seg.pointCount;
                sl.spans = pl.spans;
                cur.totalSpanSamples += pl.activeSamples;
                cur.slices.append(std::move(sl));
            }
        }
        if (!cur.slices.isEmpty())
            shards.append(std::move(cur));
    }

    const int actualWorkers = (shards.size() >= 2 && maxWorkers > 1)
        ? qMin(maxWorkers, shards.size()) : 1;

    std::atomic<quint64> bytesReadAcc{0};
    std::atomic<quint64> activeScannedAcc{0};
    QElapsedTimer progressTimer;
    progressTimer.start();

    auto emitProgressIfDue = [&](bool force, quint64 extraSkippedDone) {
        if (!onProgress) return;
        const qint64 ms = progressTimer.elapsed();
        if (!force && ms < kProgressIntervalMs) return;
        progressTimer.restart();
        const quint64 actDone = activeScannedAcc.load(std::memory_order_relaxed);
        const quint64 doneSamples = qMin(totalRecordSamples, actDone + extraSkippedDone);
        const double elapsedS = qMax(0.001, double(totalTimer.elapsed()) / 1000.0);
        const quint64 bytes = bytesReadAcc.load(std::memory_order_relaxed);
        const double mbps = (double(bytes) / (1024.0 * 1024.0)) / elapsedS;
        const double frac = (totalActiveSamples > 0)
            ? qBound(0.0, double(actDone) / double(totalActiveSamples), 1.0) : 1.0;
        const int pct = force ? 100 : qBound(1, int(frac * 99.0), 99);
        double eta = -1.0;
        if (!force && frac > 0.02)
            eta = elapsedS * (1.0 - frac) / frac;

        store->flushProgress(doneSamples, totalSkippedSamples, totalRecordSamples);

        SerialDecoder::FullDecodeProgressInfo pi;
        pi.percent = pct;
        pi.scannedSamples = doneSamples;
        pi.totalSamples = totalRecordSamples;
        pi.skippedIdleSamples = totalSkippedSamples;
        pi.bytesRead = bytes;
        pi.decodedItems = store->frameCount();
        pi.decodedGroups = store->packetCount();
        pi.throughputMBs = mbps;
        pi.etaSeconds = force ? 0.0 : eta;
        pi.cacheHit = false;
        const double skipPct = (totalRecordSamples > 0)
            ? (100.0 * double(totalSkippedSamples) / double(totalRecordSamples)) : 0.0;
        pi.stageText = QStringLiteral("串口解码 %1% · %2 MB/s · %3 帧%4")
            .arg(pct)
            .arg(mbps, 0, 'f', 0)
            .arg(pi.decodedItems)
            .arg(skipPct >= 1.0 ? QStringLiteral(" · 跳过空闲 %1%").arg(skipPct, 0, 'f', 0) : QString());
        onProgress(pi);
    };

    OnlineSerialPacketizer packetizer;
    packetizer.begin(cfg, sr, store.get());

    // 工具：运行单个分片解码，输出合并后的 CompactSerialFrame 到 sink
    auto decodeSingleShard = [&](const DecodeShard &sh,
                                 SegmentReadScratch &scratch,
                                 const std::function<void(const CompactSerialFrame *, size_t)> &sink,
                                 bool flushLive) {
        SerialBusStreamDecoder txDec;
        txDec.begin(0, cfg, sr, baseTimeMs);
        SerialBusStreamDecoder rxDec;
        if (doRx) rxDec.begin(1, cfg, sr, baseTimeMs);

        if (sh.skipToStart && sh.startGlobalSample > 0) {
            txDec.skipStrictMarkGap(sh.startGlobalSample);
            if (doRx) rxDec.skipStrictMarkGap(sh.startGlobalSample);
        }

        // 双工（RS-422）时需要按 startSample 归并 TX 与 RX 帧；单工直通 sink 零额外缓冲！
        std::vector<CompactSerialFrame> txPending;
        std::vector<CompactSerialFrame> rxPending;
        if (!doRx) {
            txDec.setCompactSink(sink);
        } else {
            txDec.setCompactSink([&](const CompactSerialFrame *f, size_t n) {
                txPending.insert(txPending.end(), f, f + n);
            });
            rxDec.setCompactSink([&](const CompactSerialFrame *f, size_t n) {
                rxPending.insert(rxPending.end(), f, f + n);
            });
        }

        auto drainDualMerged = [&](bool drainAll) {
            if (!doRx) return;
            size_t ti = 0, ri = 0;
            std::vector<CompactSerialFrame> merged;
            merged.reserve(txPending.size() + rxPending.size());
            // 若非 drainAll，安全推进到 min(txEnd, rxEnd)
            const quint64 safeLimit = drainAll
                ? std::numeric_limits<quint64>::max()
                : ((!txPending.empty() && !rxPending.empty())
                       ? qMin(txPending.back().startSample, rxPending.back().startSample)
                       : 0ULL);
            while (ti < txPending.size() && ri < rxPending.size()) {
                const auto &a = txPending[ti];
                const auto &b = rxPending[ri];
                const bool pickA = (a.startSample != b.startSample)
                    ? (a.startSample < b.startSample) : (a.busId <= b.busId);
                const auto &chosen = pickA ? a : b;
                if (!drainAll && chosen.startSample > safeLimit) break;
                merged.push_back(chosen);
                if (pickA) ++ti; else ++ri;
            }
            if (drainAll) {
                while (ti < txPending.size()) merged.push_back(txPending[ti++]);
                while (ri < rxPending.size()) merged.push_back(rxPending[ri++]);
            }
            if (!merged.empty())
                sink(merged.data(), merged.size());
            if (ti > 0) txPending.erase(txPending.begin(), txPending.begin() + ptrdiff_t(ti));
            if (ri > 0) rxPending.erase(rxPending.begin(), rxPending.begin() + ptrdiff_t(ri));
        };

        quint64 lastEndSample = sh.skipToStart ? sh.startGlobalSample : 0ULL;
        bool hasFedAny = sh.skipToStart;

        for (int si = 0; si < sh.slices.size(); ++si) {
            if (isCancelled(cancel)) break;
            const ShardSlice &sl = sh.slices.at(si);
            const SmbReplaySegment &seg = record.segments.at(sl.segIdx);
            streamSegmentActiveSpans(
                seg, wantedChs, wantedCount, sl.spans, isNet, scratch, cancel, bytesReadAcc,
                [&](quint64 gFirst, int n, const qint16 *const *ptrs) {
                    if (isCancelled(cancel) || n <= 0) return;
                    if (hasFedAny && gFirst > lastEndSample) {
                        txDec.skipStrictMarkGap(gFirst);
                        if (doRx) rxDec.skipStrictMarkGap(gFirst);
                    } else if (!hasFedAny && gFirst > 0) {
                        txDec.skipStrictMarkGap(gFirst);
                        if (doRx) rxDec.skipStrictMarkGap(gFirst);
                    }
                    hasFedAny = true;
                    lastEndSample = gFirst + quint64(n);

                    if (idxTxB >= 0 && ptrs[idxTxB]) {
                        txDec.feedDiffRawI16(ptrs[idxTxA], txScaleA, txOffA,
                                             ptrs[idxTxB], txScaleB, txOffB, n, gFirst, cancel);
                    } else if (ptrs[idxTxA]) {
                        txDec.feedRawI16(ptrs[idxTxA], n, gFirst, txScaleA, txOffA, cancel);
                    }

                    if (doRx && idxRxA >= 0 && ptrs[idxRxA]) {
                        if (idxRxB >= 0 && ptrs[idxRxB]) {
                            rxDec.feedDiffRawI16(ptrs[idxRxA], rxScaleA, rxOffA,
                                                 ptrs[idxRxB], rxScaleB, rxOffB, n, gFirst, cancel);
                        } else {
                            rxDec.feedRawI16(ptrs[idxRxA], n, gFirst, rxScaleA, rxOffA, cancel);
                        }
                    }

                    activeScannedAcc.fetch_add(quint64(n), std::memory_order_relaxed);
                    if (flushLive) {
                        if (doRx && (txPending.size() >= 4096 || rxPending.size() >= 4096))
                            drainDualMerged(false);
                        emitProgressIfDue(false, totalSkippedSamples);
                    }
                });
        }

        txDec.finish();
        if (doRx) rxDec.finish();
        drainDualMerged(true);
    };

    if (actualWorkers <= 1) {
        // 单线程零拷贝流式直写 store（SMB 及单段场景，内存恒定 ~8 MiB）
        SegmentReadScratch scratch;
        auto directSink = [&](const CompactSerialFrame *f, size_t n) {
            store->appendFrames(f, quint64(n));
            packetizer.feedFrames(f, quint64(n));
        };
        for (int i = 0; i < shards.size(); ++i) {
            if (isCancelled(cancel)) break;
            decodeSingleShard(shards.at(i), scratch, directSink, true);
        }
    } else {
        // 多核滑窗并行（同时在飞 <= actualWorkers 个分片，顺序流式提交至 store，内存严格封顶）
        struct ShardOut {
            std::unique_ptr<SpillablePodBuffer<CompactSerialFrame>> frames;
            bool done = false;
        };
        std::vector<ShardOut> results(size_t(shards.size()));
        std::mutex mtx;
        std::condition_variable cvDispatch;
        std::condition_variable cvCommit;
        int nextDispatch = 0;
        int nextCommit = 0;
        const int windowLimit = actualWorkers;

        std::vector<std::thread> workers;
        workers.reserve(size_t(actualWorkers));
        for (int w = 0; w < actualWorkers; ++w) {
            workers.emplace_back([&]() {
                setWorkerLowPriority();
                SegmentReadScratch scratch;
                for (;;) {
                    int myShard = -1;
                    {
                        std::unique_lock<std::mutex> lk(mtx);
                        cvDispatch.wait(lk, [&]() {
                            return isCancelled(cancel) ||
                                   nextDispatch >= shards.size() ||
                                   (nextDispatch - nextCommit) < windowLimit;
                        });
                        if (isCancelled(cancel) || nextDispatch >= shards.size())
                            break;
                        myShard = nextDispatch++;
                    }
                    auto buf = std::unique_ptr<SpillablePodBuffer<CompactSerialFrame>>(
                        new SpillablePodBuffer<CompactSerialFrame>("sser"));
                    decodeSingleShard(shards.at(myShard), scratch,
                                      [&](const CompactSerialFrame *f, size_t n) { buf->append(f, n); },
                                      false);
                    buf->finishWrite();
                    {
                        std::lock_guard<std::mutex> lk(mtx);
                        results[size_t(myShard)].frames = std::move(buf);
                        results[size_t(myShard)].done = true;
                    }
                    cvCommit.notify_one();
                }
            });
        }

        // 协调线程按严格分片序号流式提交并汇报进度
        while (nextCommit < shards.size()) {
            std::unique_ptr<SpillablePodBuffer<CompactSerialFrame>> readyBuf;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cvCommit.wait_for(lk, std::chrono::milliseconds(100), [&]() {
                    return results[size_t(nextCommit)].done || isCancelled(cancel);
                });
                if (isCancelled(cancel)) {
                    cvDispatch.notify_all();
                    // 若当前分片已经完成也顺便提交，保留最大化部分结果
                    if (!results[size_t(nextCommit)].done)
                        break;
                }
                if (!results[size_t(nextCommit)].done) {
                    lk.unlock();
                    emitProgressIfDue(false, totalSkippedSamples);
                    continue;
                }
                readyBuf = std::move(results[size_t(nextCommit)].frames);
                ++nextCommit;
            }
            cvDispatch.notify_all();
            if (readyBuf) {
                readyBuf->forEachChunk([&](const CompactSerialFrame *f, quint64 n) {
                    store->appendFrames(f, n);
                    packetizer.feedFrames(f, n);
                });
                readyBuf.reset();
            }
            emitProgressIfDue(false, totalSkippedSamples);
            if (isCancelled(cancel)) break;
        }
        cvDispatch.notify_all();
        for (auto &t : workers) t.join();
    }

    packetizer.finish();

    const bool cancelled = isCancelled(cancel);
    const double elapsed = double(totalTimer.elapsed());
    const QString note = formatSummaryString(elapsed, totalRecordSamples, totalSkippedSamples,
                                             cancelled, false, actualWorkers);
    store->flushProgress(cancelled ? qMin(totalRecordSamples, activeScannedAcc.load() + totalSkippedSamples)
                                   : totalRecordSamples,
                         totalSkippedSamples, totalRecordSamples);
    if (!cancelled && allowCache)
        store->finalizeAndPersist(note, elapsed);
    else
        store->markPartialFinished(note, elapsed);

    res.store = store;
    res.partial = cancelled;
    res.summaryNote = note;
    emitProgressIfDue(true, totalSkippedSamples);

    if (!cancelled)
        materializeSerialLegacyVectors(res, cfg);
    return res;
}

// ============================================================================
// SPI 全记录引擎
// ============================================================================
SpiDecodeResult decodeSpiRecording(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress,
    const std::function<void(const std::shared_ptr<const SpiDecodeStore> &store)> &onStoreReady,
    bool usePersistentCache,
    bool forceReparse)
{
    SpiDecodeResult res;
    const double sr = record.info.effectiveSampleRateHz();
    if (!cfg.enabled || !cfg.isChannelConfigValid(32) || sr <= 0.0 || record.segments.isEmpty())
        return res;

    res.valid = true;
    res.sampleRate = sr;

    const quint32 fileMask = record.info.channelMask;
    if (!(fileMask & (1u << cfg.sclkCh))) {
        res.summaryNote = QStringLiteral("记录中未包含 SCLK 通道 CH%1").arg(cfg.sclkCh + 1);
        return res;
    }

    const double baseTimeMs = -triggerTimeMs;
    const bool allowCache = usePersistentCache && !record.segments.isEmpty();
    const QString persistKey = computeSpiCacheKey(record, cfg, scaling);

    // 0) 检查持久化 .wddec 缓存（命中 0 ms 秒开，绝不重复解析）
    if (allowCache && !forceReparse) {
        auto cached = SpiDecodeStore::tryOpenCached(persistKey, baseTimeMs);
        if (cached) {
            res.store = cached;
            res.fromDiskCache = true;
            res.measuredSclkHz = cached->measuredSclkHz();
            res.samplesPerSclk = cached->samplesPerSclk();
            res.maxWordDurationMs = cached->maxWordDurationMs();
            res.summaryNote = formatSummaryString(0.0, cached->totalSamples(), cached->skippedIdleSamples(),
                                                  false, true, 1);
            if (onStoreReady) onStoreReady(cached);
            if (onProgress) {
                SerialDecoder::FullDecodeProgressInfo pi;
                pi.percent = 100;
                pi.scannedSamples = cached->totalSamples();
                pi.totalSamples = cached->totalSamples();
                pi.skippedIdleSamples = cached->skippedIdleSamples();
                pi.decodedItems = cached->wordCount();
                pi.decodedGroups = cached->transactionCount();
                pi.etaSeconds = 0.0;
                pi.cacheHit = true;
                pi.stageText = res.summaryNote;
                onProgress(pi);
            }
            materializeSpiLegacyVectors(res);
            return res;
        }
    }

    QElapsedTimer totalTimer;
    totalTimer.start();

    const bool useMosi = cfg.hasMosi() && ((fileMask & (1u << cfg.mosiCh)) != 0);
    const bool useMiso = cfg.hasMiso() && ((fileMask & (1u << cfg.misoCh)) != 0);
    const bool useCs   = cfg.hasCs()   && ((fileMask & (1u << cfg.csCh))   != 0);
    if (!useMosi && !useMiso) {
        res.summaryNote = QStringLiteral("记录中未包含已配置的 MOSI/MISO 通道");
        return res;
    }

    SpiDecoderConfig effCfg = cfg;
    if (!useMosi) effCfg.mosiCh = -1;
    if (!useMiso) effCfg.misoCh = -1;
    if (!useCs)   effCfg.csCh   = -1;

    const bool isNet = isNetworkPath(record.segments.first().filePath);

    // 1) .ovw 稀疏预扫
    if (onProgress) {
        SerialDecoder::FullDecodeProgressInfo pi;
        pi.percent = 1;
        pi.totalSamples = record.totalPoints;
        pi.stageText = QStringLiteral("正在分析 SPI 概览活跃区间...");
        onProgress(pi);
    }
    const QVector<SegmentPlan> plans = buildSpiActivityPlan(record, effCfg, scaling, sr, isNet, cancel);
    if (isCancelled(cancel)) {
        res.partial = true;
        res.summaryNote = QStringLiteral("已中止");
        return res;
    }

    quint64 totalRecordSamples = 0;
    quint64 totalActiveSamples = 0;
    quint64 totalSkippedSamples = 0;
    int activeSegCount = 0;
    for (int s = 0; s < record.segments.size(); ++s) {
        totalRecordSamples += record.segments.at(s).pointCount;
        totalActiveSamples += plans.at(s).activeSamples;
        totalSkippedSamples += plans.at(s).skippedSamples;
        if (plans.at(s).activeSamples > 0) ++activeSegCount;
    }

    const QString storeKey = allowCache ? persistKey : makeEphemeralKey("spi");
    auto store = std::make_shared<SpiDecodeStore>();
    if (!store->beginStreaming(storeKey, sr, baseTimeMs, qBound(4, effCfg.wordBits, 32),
                               useMosi, useMiso, useCs)) {
        res.summaryNote = QStringLiteral("无法创建 SPI 解码临时存储");
        return res;
    }
    if (onStoreReady) onStoreReady(store);

    if (totalActiveSamples == 0) {
        const double elapsed = double(totalTimer.elapsed());
        store->flushProgress(totalRecordSamples, totalSkippedSamples, totalRecordSamples);
        const QString note = formatSummaryString(elapsed, totalRecordSamples, totalSkippedSamples, false, false, 1);
        if (allowCache) store->finalizeAndPersist(note, elapsed);
        else            store->markPartialFinished(note, elapsed);
        res.store = store;
        res.summaryNote = note;
        if (onProgress) {
            SerialDecoder::FullDecodeProgressInfo pi;
            pi.percent = 100;
            pi.scannedSamples = totalRecordSamples;
            pi.totalSamples = totalRecordSamples;
            pi.skippedIdleSamples = totalSkippedSamples;
            pi.etaSeconds = 0.0;
            pi.stageText = note;
            onProgress(pi);
        }
        return res;
    }

    // 组装所需通道表
    int wantedChs[4] = {effCfg.sclkCh, -1, -1, -1};
    int wantedCount = 1;
    const int idxSclk = 0;
    int idxMosi = -1, idxMiso = -1, idxCs = -1;
    if (useMosi) { idxMosi = wantedCount; wantedChs[wantedCount++] = effCfg.mosiCh; }
    if (useMiso) { idxMiso = wantedCount; wantedChs[wantedCount++] = effCfg.misoCh; }
    if (useCs)   { idxCs   = wantedCount; wantedChs[wantedCount++] = effCfg.csCh; }

    auto makeSpec = [&](int ch) -> SpiBusStreamDecoder::RawChannelSpec {
        SpiBusStreamDecoder::RawChannelSpec sp;
        if (ch >= 0 && ch < 32) {
            sp.scale = scaling[size_t(ch)].inverted ? -scaling[size_t(ch)].scale : scaling[size_t(ch)].scale;
            sp.offset = scaling[size_t(ch)].offset;
            sp.grounded = scaling[size_t(ch)].grounded;
        }
        return sp;
    };
    const auto sclkSpec = makeSpec(effCfg.sclkCh);
    const auto mosiSpec = makeSpec(effCfg.mosiCh);
    const auto misoSpec = makeSpec(effCfg.misoCh);
    const auto csSpec   = makeSpec(effCfg.csCh);

    const int csIdle = effCfg.csActiveLow ? 1 : 0;
    const int cpol = effCfg.cpol & 1;

    // 2) 本地盘多核并行分片切分
    const int hwThreads = int(std::thread::hardware_concurrency());
    const bool enableParallel = !isNet && activeSegCount >= 2 && totalActiveSamples >= 2000000ULL && hwThreads >= 2;
    const int maxWorkers = enableParallel ? qBound(2, hwThreads - 2, 6) : 1;

    const double halfH = 0.5 * qMax(0.0, effCfg.hysteresisV);
    const double csHiThr = effCfg.effectiveCsThresh() + halfH;
    const double csLoThr = effCfg.effectiveCsThresh() - halfH;
    const double clkHiThr = effCfg.effectiveSclkThresh() + halfH;
    const double clkLoThr = effCfg.effectiveSclkThresh() - halfH;
    const quint64 idleTimeoutSamples = qMax<quint64>(
        1ULL, quint64(qRound64(qMax(0.01, effCfg.idleTimeoutUs) * 1e-6 * sr)));

    auto findSpiSegCut = [&](int segIdx, quint32 &outCutOffset, int &outSteadySclk) -> bool {
        const SmbReplaySegment &seg = record.segments.at(segIdx);
        const SegmentPlan &pl = plans.at(segIdx);
        const SegmentPlan &prevPl = plans.at(segIdx - 1);
        const quint32 prevPts = record.segments.at(segIdx - 1).pointCount;

        const bool prevIdleAtEnd = prevPl.spans.isEmpty() || prevPl.spans.last().end + 256u <= prevPts;
        const bool curIdleAtStart = pl.spans.isEmpty() || pl.spans.first().start >= 256u;
        if (prevIdleAtEnd || curIdleAtStart) {
            outCutOffset = 0u;
            outSteadySclk = (!useCs && pl.firstSteadySclk >= 0) ? pl.firstSteadySclk : cpol;
            return true;
        }

        // 窥视段首最多 64K 样点寻找安全空闲切点（有 CS 仅读 SCLK+CS，无 CS 仅读 SCLK）
        int peekChs[2] = {effCfg.sclkCh, useCs ? effCfg.csCh : -1};
        const int peekCnt = useCs ? 2 : 1;
        std::vector<qint16> head[4];
        quint32 gotPts = 0;
        const quint32 needRun = useCs ? 8u : quint32(qMin<quint64>(kPeekMaxSamples - 16u, idleTimeoutSamples + 8ULL));
        if (!useCs && idleTimeoutSamples + 32ULL >= kPeekMaxSamples) return false;
        if (!peekSegmentHeadChannels(seg, peekChs, peekCnt, kPeekMaxSamples, head, gotPts) ||
            gotPts <= needRun + 4u)
            return false;

        quint32 run = 0;
        int curClkLvl = -1;
        for (quint32 i = 0; i < gotPts; ++i) {
            const double vClk = sclkSpec.grounded ? sclkSpec.offset
                                                  : (double(head[0][i]) * sclkSpec.scale + sclkSpec.offset);
            const int clkLvl = (vClk >= clkHiThr) ? 1 : ((vClk <= clkLoThr) ? 0 : -1);
            bool ok = (clkLvl >= 0);
            if (ok && useCs) {
                const double vCs = csSpec.grounded ? csSpec.offset
                                                   : (double(head[1][i]) * csSpec.scale + csSpec.offset);
                const bool idleCs = (csIdle == 1) ? (vCs >= csHiThr) : (vCs <= csLoThr);
                ok = idleCs;
            }
            if (ok && (curClkLvl < 0 || clkLvl == curClkLvl)) {
                curClkLvl = clkLvl;
                ++run;
                if (run >= needRun) {
                    outCutOffset = i - 3u;
                    outSteadySclk = curClkLvl;
                    return true;
                }
            } else {
                run = ok ? 1u : 0u;
                curClkLvl = ok ? clkLvl : -1;
            }
        }
        return false;
    };

    QVector<DecodeShard> shards;
    if (!enableParallel) {
        DecodeShard sh;
        sh.shardId = 0;
        sh.skipToStart = false;
        sh.initialSteadySclk = cpol;
        sh.initialSteadyCs = csIdle;
        for (int s = 0; s < record.segments.size(); ++s) {
            sh.skippedSamples += plans.at(s).skippedSamples;
            if (plans.at(s).activeSamples == 0) continue;
            ShardSlice sl;
            sl.segIdx = s;
            sl.localStart = 0u;
            sl.localEnd = record.segments.at(s).pointCount;
            sl.spans = plans.at(s).spans;
            sh.slices.append(std::move(sl));
            sh.totalSpanSamples += plans.at(s).activeSamples;
        }
        if (!sh.slices.isEmpty()) shards.append(std::move(sh));
    } else {
        DecodeShard cur;
        cur.shardId = 0;
        cur.skipToStart = false;
        cur.initialSteadySclk = cpol;
        cur.initialSteadyCs = csIdle;
        for (int s = 0; s < record.segments.size(); ++s) {
            const SmbReplaySegment &seg = record.segments.at(s);
            const SegmentPlan &pl = plans.at(s);
            if (s > 0 && !cur.slices.isEmpty()) {
                quint32 cutOff = 0;
                int steadySclk = cpol;
                if (findSpiSegCut(s, cutOff, steadySclk)) {
                    if (cutOff > 0 && pl.activeSamples > 0) {
                        QVector<ActiveSpan> headSpans = clipSpansToRange(pl.spans, 0u, cutOff);
                        if (!headSpans.isEmpty()) {
                            ShardSlice sl;
                            sl.segIdx = s;
                            sl.localStart = 0u;
                            sl.localEnd = cutOff;
                            sl.spans = std::move(headSpans);
                            for (int i = 0; i < sl.spans.size(); ++i)
                                cur.totalSpanSamples += quint64(sl.spans.at(i).end - sl.spans.at(i).start);
                            cur.slices.append(std::move(sl));
                        }
                    }
                    shards.append(std::move(cur));
                    cur = DecodeShard{};
                    cur.shardId = shards.size();
                    cur.skipToStart = true;
                    cur.startGlobalSample = seg.firstPoint + quint64(cutOff);
                    cur.initialSteadySclk = steadySclk;
                    cur.initialSteadyCs = csIdle;
                    if (pl.activeSamples > 0 && cutOff < seg.pointCount) {
                        QVector<ActiveSpan> tailSpans = clipSpansToRange(pl.spans, cutOff, seg.pointCount);
                        if (!tailSpans.isEmpty()) {
                            ShardSlice sl;
                            sl.segIdx = s;
                            sl.localStart = cutOff;
                            sl.localEnd = seg.pointCount;
                            sl.spans = std::move(tailSpans);
                            for (int i = 0; i < sl.spans.size(); ++i)
                                cur.totalSpanSamples += quint64(sl.spans.at(i).end - sl.spans.at(i).start);
                            cur.slices.append(std::move(sl));
                        }
                    }
                    cur.skippedSamples += pl.skippedSamples;
                    continue;
                }
            }
            cur.skippedSamples += pl.skippedSamples;
            if (pl.activeSamples > 0) {
                ShardSlice sl;
                sl.segIdx = s;
                sl.localStart = 0u;
                sl.localEnd = seg.pointCount;
                sl.spans = pl.spans;
                cur.totalSpanSamples += pl.activeSamples;
                cur.slices.append(std::move(sl));
            }
        }
        if (!cur.slices.isEmpty())
            shards.append(std::move(cur));
    }

    const int actualWorkers = (shards.size() >= 2 && maxWorkers > 1)
        ? qMin(maxWorkers, shards.size()) : 1;

    std::atomic<quint64> bytesReadAcc{0};
    std::atomic<quint64> activeScannedAcc{0};
    QElapsedTimer progressTimer;
    progressTimer.start();

    auto emitProgressIfDue = [&](bool force) {
        if (!onProgress) return;
        const qint64 ms = progressTimer.elapsed();
        if (!force && ms < kProgressIntervalMs) return;
        progressTimer.restart();
        const quint64 actDone = activeScannedAcc.load(std::memory_order_relaxed);
        const quint64 doneSamples = qMin(totalRecordSamples, actDone + totalSkippedSamples);
        const double elapsedS = qMax(0.001, double(totalTimer.elapsed()) / 1000.0);
        const quint64 bytes = bytesReadAcc.load(std::memory_order_relaxed);
        const double mbps = (double(bytes) / (1024.0 * 1024.0)) / elapsedS;
        const double frac = (totalActiveSamples > 0)
            ? qBound(0.0, double(actDone) / double(totalActiveSamples), 1.0) : 1.0;
        const int pct = force ? 100 : qBound(1, int(frac * 99.0), 99);
        double eta = -1.0;
        if (!force && frac > 0.02)
            eta = elapsedS * (1.0 - frac) / frac;

        store->flushProgress(doneSamples, totalSkippedSamples, totalRecordSamples);

        SerialDecoder::FullDecodeProgressInfo pi;
        pi.percent = pct;
        pi.scannedSamples = doneSamples;
        pi.totalSamples = totalRecordSamples;
        pi.skippedIdleSamples = totalSkippedSamples;
        pi.bytesRead = bytes;
        pi.decodedItems = store->wordCount();
        pi.decodedGroups = store->transactionCount();
        pi.throughputMBs = mbps;
        pi.etaSeconds = force ? 0.0 : eta;
        pi.cacheHit = false;
        const double skipPct = (totalRecordSamples > 0)
            ? (100.0 * double(totalSkippedSamples) / double(totalRecordSamples)) : 0.0;
        pi.stageText = QStringLiteral("SPI 解码 %1% · %2 MB/s · %3 事务 / %4 字%5")
            .arg(pct)
            .arg(mbps, 0, 'f', 0)
            .arg(pi.decodedGroups)
            .arg(pi.decodedItems)
            .arg(skipPct >= 1.0 ? QStringLiteral(" · 跳过空闲 %1%").arg(skipPct, 0, 'f', 0) : QString());
        onProgress(pi);
    };

    QVector<double> allHalfPeriods;
    double maxWordDurMs = 0.0;

    auto decodeSingleShard = [&](const DecodeShard &sh,
                                 SegmentReadScratch &scratch,
                                 const SpiBusStreamDecoder::CompactWordSink &wordSink,
                                 const SpiBusStreamDecoder::CompactTxSink &txSink,
                                 QVector<double> &outHalfPeriods,
                                 double &outMaxWordDurMs,
                                 bool flushLive) {
        SpiBusStreamDecoder dec;
        dec.begin(effCfg, sr, baseTimeMs);
        dec.setCompactSinks(wordSink, txSink, 0ULL, 0u);

        if (sh.skipToStart && sh.startGlobalSample >= 2ULL)
            dec.skipStrictIdleGap(sh.startGlobalSample, sh.initialSteadySclk, sh.initialSteadyCs);

        quint64 lastEndSample = sh.skipToStart ? sh.startGlobalSample : 0ULL;
        bool hasFedAny = sh.skipToStart;

        for (int si = 0; si < sh.slices.size(); ++si) {
            if (isCancelled(cancel)) break;
            const ShardSlice &sl = sh.slices.at(si);
            const SmbReplaySegment &seg = record.segments.at(sl.segIdx);
            const int segFirstClk = (!useCs && plans.at(sl.segIdx).firstSteadySclk >= 0)
                ? plans.at(sl.segIdx).firstSteadySclk : cpol;

            streamSegmentActiveSpans(
                seg, wantedChs, wantedCount, sl.spans, isNet, scratch, cancel, bytesReadAcc,
                [&](quint64 gFirst, int n, const qint16 *const *ptrs) {
                    if (isCancelled(cancel) || n <= 0 || !ptrs[idxSclk]) return;
                    if (hasFedAny && gFirst > lastEndSample) {
                        dec.skipStrictIdleGap(gFirst, segFirstClk, csIdle);
                    } else if (!hasFedAny && gFirst >= 2ULL) {
                        dec.skipStrictIdleGap(gFirst, segFirstClk, csIdle);
                    }
                    hasFedAny = true;
                    lastEndSample = gFirst + quint64(n);

                    dec.feedRawI16(ptrs[idxSclk], sclkSpec,
                                   (idxMosi >= 0) ? ptrs[idxMosi] : nullptr, mosiSpec,
                                   (idxMiso >= 0) ? ptrs[idxMiso] : nullptr, misoSpec,
                                   (idxCs >= 0)   ? ptrs[idxCs]   : nullptr, csSpec,
                                   n, gFirst, cancel);
                    activeScannedAcc.fetch_add(quint64(n), std::memory_order_relaxed);
                    if (flushLive) emitProgressIfDue(false);
                });
        }

        dec.finish();
        outHalfPeriods = dec.halfPeriodSamples();
        outMaxWordDurMs = dec.maxWordDurationMs();
    };

    if (actualWorkers <= 1) {
        SegmentReadScratch scratch;
        auto wordSink = [&](const CompactSpiWord *w, size_t n) {
            store->appendWords(w, quint64(n));
        };
        auto txSink = [&](const CompactSpiTransaction *t, size_t n) {
            store->appendTransactions(t, quint64(n));
        };
        for (int i = 0; i < shards.size(); ++i) {
            if (isCancelled(cancel)) break;
            QVector<double> hp;
            double mwd = 0.0;
            decodeSingleShard(shards.at(i), scratch, wordSink, txSink, hp, mwd, true);
            maxWordDurMs = qMax(maxWordDurMs, mwd);
            const int room = qMax(0, 65536 - allHalfPeriods.size());
            if (room > 0 && !hp.isEmpty()) {
                const int take = qMin(room, hp.size());
                allHalfPeriods.reserve(allHalfPeriods.size() + take);
                for (int k = 0; k < take; ++k) allHalfPeriods.append(hp.at(k));
            }
        }
    } else {
        struct ShardOut {
            std::unique_ptr<SpillablePodBuffer<CompactSpiWord>> words;
            std::unique_ptr<SpillablePodBuffer<CompactSpiTransaction>> txs;
            QVector<double> halfPeriods;
            double maxWordDurMs = 0.0;
            bool done = false;
        };
        std::vector<ShardOut> results(size_t(shards.size()));
        std::mutex mtx;
        std::condition_variable cvDispatch;
        std::condition_variable cvCommit;
        int nextDispatch = 0;
        int nextCommit = 0;
        const int windowLimit = actualWorkers;

        std::vector<std::thread> workers;
        workers.reserve(size_t(actualWorkers));
        for (int w = 0; w < actualWorkers; ++w) {
            workers.emplace_back([&]() {
                setWorkerLowPriority();
                SegmentReadScratch scratch;
                for (;;) {
                    int myShard = -1;
                    {
                        std::unique_lock<std::mutex> lk(mtx);
                        cvDispatch.wait(lk, [&]() {
                            return isCancelled(cancel) ||
                                   nextDispatch >= shards.size() ||
                                   (nextDispatch - nextCommit) < windowLimit;
                        });
                        if (isCancelled(cancel) || nextDispatch >= shards.size())
                            break;
                        myShard = nextDispatch++;
                    }
                    auto wBuf = std::unique_ptr<SpillablePodBuffer<CompactSpiWord>>(
                        new SpillablePodBuffer<CompactSpiWord>("sspiw"));
                    auto tBuf = std::unique_ptr<SpillablePodBuffer<CompactSpiTransaction>>(
                        new SpillablePodBuffer<CompactSpiTransaction>("sspit"));
                    QVector<double> hp;
                    double mwd = 0.0;
                    decodeSingleShard(shards.at(myShard), scratch,
                                      [&](const CompactSpiWord *p, size_t n) { wBuf->append(p, n); },
                                      [&](const CompactSpiTransaction *p, size_t n) { tBuf->append(p, n); },
                                      hp, mwd, false);
                    wBuf->finishWrite();
                    tBuf->finishWrite();
                    {
                        std::lock_guard<std::mutex> lk(mtx);
                        results[size_t(myShard)].words = std::move(wBuf);
                        results[size_t(myShard)].txs = std::move(tBuf);
                        results[size_t(myShard)].halfPeriods = std::move(hp);
                        results[size_t(myShard)].maxWordDurMs = mwd;
                        results[size_t(myShard)].done = true;
                    }
                    cvCommit.notify_one();
                }
            });
        }

        quint64 committedWords = 0;
        quint32 committedTxs = 0;
        std::vector<CompactSpiWord> rebasedWords;
        std::vector<CompactSpiTransaction> rebasedTxs;

        while (nextCommit < shards.size()) {
            ShardOut ready;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cvCommit.wait_for(lk, std::chrono::milliseconds(100), [&]() {
                    return results[size_t(nextCommit)].done || isCancelled(cancel);
                });
                if (isCancelled(cancel) && !results[size_t(nextCommit)].done) {
                    cvDispatch.notify_all();
                    break;
                }
                if (!results[size_t(nextCommit)].done) {
                    lk.unlock();
                    emitProgressIfDue(false);
                    continue;
                }
                ready = std::move(results[size_t(nextCommit)]);
                ++nextCommit;
            }
            cvDispatch.notify_all();

            const quint64 wordBase = committedWords;
            const quint32 txBase = committedTxs;

            if (ready.words) {
                ready.words->forEachChunk([&](const CompactSpiWord *p, quint64 n) {
                    if (txBase == 0) {
                        store->appendWords(p, n);
                    } else {
                        rebasedWords.assign(p, p + n);
                        for (size_t i = 0; i < rebasedWords.size(); ++i)
                            rebasedWords[i].transactionId += txBase;
                        store->appendWords(rebasedWords.data(), quint64(rebasedWords.size()));
                    }
                    committedWords += n;
                });
                ready.words.reset();
            }
            if (ready.txs) {
                ready.txs->forEachChunk([&](const CompactSpiTransaction *p, quint64 n) {
                    if (wordBase == 0) {
                        store->appendTransactions(p, n);
                    } else {
                        rebasedTxs.assign(p, p + n);
                        for (size_t i = 0; i < rebasedTxs.size(); ++i)
                            rebasedTxs[i].firstWordIdx += wordBase;
                        store->appendTransactions(rebasedTxs.data(), quint64(rebasedTxs.size()));
                    }
                    committedTxs += quint32(n);
                });
                ready.txs.reset();
            }
            maxWordDurMs = qMax(maxWordDurMs, ready.maxWordDurMs);
            const int room = qMax(0, 65536 - allHalfPeriods.size());
            if (room > 0 && !ready.halfPeriods.isEmpty()) {
                const int take = qMin(room, ready.halfPeriods.size());
                allHalfPeriods.reserve(allHalfPeriods.size() + take);
                for (int k = 0; k < take; ++k) allHalfPeriods.append(ready.halfPeriods.at(k));
            }

            emitProgressIfDue(false);
            if (isCancelled(cancel)) break;
        }
        cvDispatch.notify_all();
        for (auto &t : workers) t.join();
    }

    SpiBusStreamDecoder::computeSignalMeta(sr, allHalfPeriods, maxWordDurMs, res);
    store->updateSignalMeta(res.measuredSclkHz, res.samplesPerSclk, res.maxWordDurationMs);

    const bool cancelled = isCancelled(cancel);
    const double elapsed = double(totalTimer.elapsed());
    const QString note = formatSummaryString(elapsed, totalRecordSamples, totalSkippedSamples,
                                             cancelled, false, actualWorkers);
    store->flushProgress(cancelled ? qMin(totalRecordSamples, activeScannedAcc.load() + totalSkippedSamples)
                                   : totalRecordSamples,
                         totalSkippedSamples, totalRecordSamples);
    if (!cancelled && allowCache)
        store->finalizeAndPersist(note, elapsed);
    else
        store->markPartialFinished(note, elapsed);

    res.store = store;
    res.partial = cancelled;
    res.summaryNote = note;
    emitProgressIfDue(true);

    if (!cancelled)
        materializeSpiLegacyVectors(res);
    return res;
}

// ============================================================================
// 通用四总线（I²C / CAN / ARINC 429 / MIL-STD-1553B）全记录流式外存引擎
// ============================================================================

namespace {

void materializeGenericBusLegacyVectors(BusDecodeResult &res)
{
    if (!res.store) return;
    const quint64 n = res.store->frameCount();
    if (n == 0 || n > kMaterializeLimit) return;
    res.frames.clear();
    res.frames.reserve(int(n));
    for (quint64 i = 0; i < n; ++i)
        res.frames.append(res.frameAt(i));
}

QVector<SegmentPlan> buildGenericBusActivityPlan(
    const SmbReplayRecording &record,
    const GenericBusFullConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double sampleRate,
    bool isNet,
    const std::atomic_bool *cancel)
{
    const int nSeg = record.segments.size();
    QVector<SegmentPlan> plans(nSeg);
    if (nSeg == 0) return plans;

    const int chA = cfg.primaryChannel();
    const int chB = cfg.secondaryChannel();
    const quint32 fileMask = record.info.channelMask;
    const bool hasB = (chB >= 0 && chB < 32 && ((fileMask & (1u << chB)) != 0));
    quint32 wantedMask = (chA >= 0 && chA < 32) ? (1u << chA) : 0u;
    if (hasB) wantedMask |= (1u << chB);

    double estBitrate = 100000.0;
    if (cfg.bus == ProtocolBusKind::Can) estBitrate = qMax(5000, cfg.can.bitrate);
    else if (cfg.bus == ProtocolBusKind::Arinc429) estBitrate = qMax(1000, cfg.a429.bitrate);
    else if (cfg.bus == ProtocolBusKind::Mil1553) estBitrate = qMax(100000, cfg.m1553.bitrate);
    const double spb = qMax(2.0, sampleRate / estBitrate);
    const quint32 margin = qBound<quint32>(4096u, quint32(std::ceil(spb * 512.0)), 65536u);

    auto scanOneSeg = [&](int s) {
        if (isCancelled(cancel)) return;
        const SmbReplaySegment &seg = record.segments.at(s);
        SegmentPlan &pl = plans[s];
        if (seg.pointCount == 0) return;

        quint32 bucketPts = 0, bucketCnt = 0;
        QVector<QVector<qint16>> mm;
        if (!readSegmentOverviewChannels(record, seg, wantedMask, bucketPts, bucketCnt, mm) ||
            bucketPts == 0 || bucketCnt == 0 ||
            chA < 0 || chA >= mm.size() || mm.at(chA).size() < int(bucketCnt * 2u) ||
            (hasB && (chB >= mm.size() || mm.at(chB).size() < int(bucketCnt * 2u)))) {
            pl.hasOvw = false;
            pl.fullyActive = true;
            pl.spans.append(ActiveSpan{0u, seg.pointCount});
            return;
        }

        pl.hasOvw = true;
        const qint16 *pA = mm.at(chA).constData();
        const qint16 *pB = hasB ? mm.at(chB).constData() : nullptr;

        auto bucketStrictIdle = [&](quint32 b) -> bool {
            double aLo = 0.0, aHi = 0.0;
            bucketVoltageBounds(pA[b * 2u], pA[b * 2u + 1u], scaling[size_t(chA)], aLo, aHi);
            double bLo = 0.0, bHi = 0.0;
            if (pB)
                bucketVoltageBounds(pB[b * 2u], pB[b * 2u + 1u], scaling[size_t(chB)], bLo, bHi);

            switch (cfg.bus) {
            case ProtocolBusKind::I2c: {
                if (!pB) return false;
                const double h = 0.5 * qMax(0.0, cfg.i2c.hysteresisV);
                return (aLo >= cfg.i2c.sclThreshV + h) && (bLo >= cfg.i2c.sdaThreshV + h);
            }
            case ProtocolBusKind::Can: {
                const double h = 0.5 * qMax(0.0, cfg.can.hysteresisV);
                const double sigLo = pB ? (aLo - bHi) : aLo;
                const double sigHi = pB ? (aHi - bLo) : aHi;
                return cfg.can.invertLogic ? (sigHi <= cfg.can.thresholdV - h)
                                           : (sigLo >= cfg.can.thresholdV + h);
            }
            case ProtocolBusKind::Arinc429: {
                const double sigLo = pB ? (aLo - bHi) : aLo;
                const double sigHi = pB ? (aHi - bLo) : aHi;
                return (sigHi < cfg.a429.highThreshV) && (sigLo > cfg.a429.lowThreshV);
            }
            case ProtocolBusKind::Mil1553:
            default: {
                const double sigLo = pB ? (aLo - bHi) : aLo;
                const double sigHi = pB ? (aHi - bLo) : aHi;
                return (sigHi < cfg.m1553.highThreshV) && (sigLo > cfg.m1553.lowThreshV);
            }
            }
        };

        bool inRun = false;
        quint32 runStart = 0;
        for (quint32 b = 0; b < bucketCnt; ++b) {
            const bool active = !bucketStrictIdle(b);
            const quint32 bStart = quint32(qMin<quint64>(seg.pointCount, quint64(b) * bucketPts));
            const quint32 bEnd   = quint32(qMin<quint64>(seg.pointCount, quint64(b + 1u) * bucketPts));
            if (active) {
                if (!inRun) {
                    inRun = true;
                    runStart = (bStart > margin) ? (bStart - margin) : 0u;
                }
            } else if (inRun) {
                const quint32 runEnd = quint32(qMin<quint64>(seg.pointCount, quint64(bStart) + margin));
                pl.spans.append(ActiveSpan{runStart, runEnd});
                inRun = false;
            }
            if (b + 1u == bucketCnt && inRun) {
                const quint32 runEnd = quint32(qMin<quint64>(seg.pointCount, quint64(bEnd) + margin));
                pl.spans.append(ActiveSpan{runStart, runEnd});
                inRun = false;
            }
        }
        const quint64 covered = quint64(bucketCnt) * quint64(bucketPts);
        if (covered < quint64(seg.pointCount)) {
            const quint32 tailStart = (covered > margin) ? quint32(covered - margin) : 0u;
            pl.spans.append(ActiveSpan{tailStart, seg.pointCount});
        }
    };

    const int nWorkers = (!isNet && nSeg >= 16)
        ? qBound(2, int(std::thread::hardware_concurrency()), 4) : 1;
    if (nWorkers <= 1) {
        for (int s = 0; s < nSeg; ++s) scanOneSeg(s);
    } else {
        std::atomic<int> nextSeg{0};
        std::vector<std::thread> threads;
        threads.reserve(size_t(nWorkers));
        for (int w = 0; w < nWorkers; ++w) {
            threads.emplace_back([&]() {
                setWorkerLowPriority();
                for (;;) {
                    if (isCancelled(cancel)) break;
                    const int s = nextSeg.fetch_add(1, std::memory_order_relaxed);
                    if (s >= nSeg) break;
                    scanOneSeg(s);
                }
            });
        }
        for (auto &t : threads) t.join();
    }

    propagateMarginsAndSummarize(record, plans, margin, false);
    return plans;
}

} // namespace

QString computeGenericBusCacheKey(
    const SmbReplayRecording &record,
    const GenericBusFullConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling)
{
    QCryptographicHash h(QCryptographicHash::Sha256);
    hashString(h, QStringLiteral("WD_GENERIC_BUS_V1"));
    hashString(h, QFileInfo(record.info.directory).canonicalFilePath());
    hashVal(h, record.info.recordId);
    hashVal(h, record.round);
    hashVal(h, record.totalPoints);
    hashVal(h, record.info.effectiveSampleRateHz());
    hashVal(h, int(record.segments.size()));
    if (!record.segments.isEmpty()) {
        const QFileInfo fiFirst(record.segments.first().filePath);
        const QFileInfo fiLast(record.segments.last().filePath);
        hashVal(h, fiFirst.size());
        hashVal(h, fiLast.size());
        hashVal(h, fiLast.lastModified().toMSecsSinceEpoch());
    }

    const int bKind = int(cfg.bus);
    hashVal(h, bKind);
    const int chA = cfg.primaryChannel();
    const int chB = cfg.secondaryChannel();
    hashVal(h, chA);
    hashVal(h, chB);
    if (chA >= 0 && chA < 32) {
        hashVal(h, effectiveScale(scaling[size_t(chA)]));
        hashVal(h, scaling[size_t(chA)].offset);
    }
    if (chB >= 0 && chB < 32) {
        hashVal(h, effectiveScale(scaling[size_t(chB)]));
        hashVal(h, scaling[size_t(chB)].offset);
    }

    switch (cfg.bus) {
    case ProtocolBusKind::I2c:
        hashVal(h, cfg.i2c.sclThreshV);
        hashVal(h, cfg.i2c.sdaThreshV);
        hashVal(h, cfg.i2c.hysteresisV);
        hashVal(h, cfg.i2c.includeRwInAddress);
        hashVal(h, int(cfg.i2c.radix));
        break;
    case ProtocolBusKind::Can:
        hashVal(h, cfg.can.differential);
        hashVal(h, cfg.can.bitrate);
        hashVal(h, cfg.can.samplePointPct);
        hashVal(h, cfg.can.thresholdV);
        hashVal(h, cfg.can.hysteresisV);
        hashVal(h, cfg.can.invertLogic);
        hashVal(h, cfg.can.enableDbc);
        hashString(h, cfg.can.dbcFilePath);
        hashVal(h, int(cfg.can.radix));
        break;
    case ProtocolBusKind::Arinc429:
        hashVal(h, cfg.a429.differential);
        hashVal(h, cfg.a429.bitrate);
        hashVal(h, cfg.a429.highThreshV);
        hashVal(h, cfg.a429.lowThreshV);
        hashVal(h, cfg.a429.hysteresisV);
        hashVal(h, cfg.a429.oddParity);
        hashVal(h, cfg.a429.decodeEngineeringUnits);
        hashVal(h, int(cfg.a429.radix));
        break;
    case ProtocolBusKind::Mil1553:
        hashVal(h, cfg.m1553.differential);
        hashVal(h, cfg.m1553.bitrate);
        hashVal(h, cfg.m1553.highThreshV);
        hashVal(h, cfg.m1553.lowThreshV);
        hashVal(h, cfg.m1553.hysteresisV);
        hashVal(h, cfg.m1553.checkTransactionRules);
        hashVal(h, int(cfg.m1553.radix));
        break;
    default:
        break;
    }

    return QStringLiteral("gbus_") + QString::fromLatin1(h.result().toHex().left(28));
}

bool tryOpenCachedGenericBus(
    const SmbReplayRecording &record,
    const GenericBusFullConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    BusDecodeResult &outResult,
    QString *outCacheKey)
{
    const double sr = record.info.effectiveSampleRateHz();
    if (!cfg.isValid(32) || sr <= 0.0 || record.segments.isEmpty())
        return false;
    const QString key = computeGenericBusCacheKey(record, cfg, scaling);
    if (outCacheKey) *outCacheKey = key;
    auto cached = BusDecodeStore::tryOpenCached(key, int(cfg.bus), -triggerTimeMs);
    if (!cached)
        return false;
    outResult = BusDecodeResult{};
    outResult.valid = true;
    outResult.bus = cfg.bus;
    outResult.fromDiskCache = true;
    outResult.sampleRate = sr;
    outResult.store = cached;
    outResult.summaryNote = formatSummaryString(0.0, cached->totalSamples(), cached->skippedIdleSamples(),
                                                false, true, 1);
    materializeGenericBusLegacyVectors(outResult);
    return true;
}

BusDecodeResult decodeGenericBusRecording(
    const SmbReplayRecording &record,
    const GenericBusFullConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress,
    const std::function<void(const std::shared_ptr<const BusDecodeStore> &store)> &onStoreReady,
    bool usePersistentCache,
    bool forceReparse)
{
    BusDecodeResult res;
    res.bus = cfg.bus;
    const double sr = record.info.effectiveSampleRateHz();
    if (!cfg.isValid(32) || sr <= 0.0 || record.segments.isEmpty())
        return res;

    const quint32 fileMask = record.info.channelMask;
    const int chA = cfg.primaryChannel();
    const int chB = cfg.secondaryChannel();
    if (chA < 0 || chA >= 32 || !(fileMask & (1u << chA)) ||
        (chB >= 0 && !(fileMask & (1u << chB)))) {
        res.summaryNote = QStringLiteral("记录文件中未包含当前总线所需通道");
        return res;
    }

    res.valid = true;
    res.sampleRate = sr;
    const double baseTimeMs = -triggerTimeMs;
    const bool allowCache = usePersistentCache && !record.segments.isEmpty();
    const QString persistKey = computeGenericBusCacheKey(record, cfg, scaling);

    if (allowCache && !forceReparse) {
        auto cached = BusDecodeStore::tryOpenCached(persistKey, int(cfg.bus), baseTimeMs);
        if (cached) {
            res.store = cached;
            res.fromDiskCache = true;
            res.summaryNote = formatSummaryString(0.0, cached->totalSamples(), cached->skippedIdleSamples(),
                                                  false, true, 1);
            if (onStoreReady) onStoreReady(cached);
            if (onProgress) {
                SerialDecoder::FullDecodeProgressInfo pi;
                pi.percent = 100;
                pi.scannedSamples = cached->totalSamples();
                pi.totalSamples = cached->totalSamples();
                pi.skippedIdleSamples = cached->skippedIdleSamples();
                pi.decodedItems = cached->frameCount();
                pi.etaSeconds = 0.0;
                pi.cacheHit = true;
                pi.stageText = res.summaryNote;
                onProgress(pi);
            }
            materializeGenericBusLegacyVectors(res);
            return res;
        }
    }

    QElapsedTimer totalTimer;
    totalTimer.start();

    const bool isNet = isNetworkPath(record.segments.first().filePath);
    if (onProgress) {
        SerialDecoder::FullDecodeProgressInfo pi;
        pi.percent = 1;
        pi.totalSamples = record.totalPoints;
        pi.stageText = QStringLiteral("正在分析 %1 概览活跃区间...").arg(BusProtocolDecoders::busDisplayName(cfg.bus));
        onProgress(pi);
    }

    const QVector<SegmentPlan> plans = buildGenericBusActivityPlan(record, cfg, scaling, sr, isNet, cancel);
    if (isCancelled(cancel)) {
        res.partial = true;
        res.summaryNote = QStringLiteral("已中止");
        return res;
    }

    quint64 totalRecordSamples = 0;
    quint64 totalActiveSamples = 0;
    quint64 totalSkippedSamples = 0;
    for (int s = 0; s < record.segments.size(); ++s) {
        totalRecordSamples += record.segments.at(s).pointCount;
        totalActiveSamples += plans.at(s).activeSamples;
        totalSkippedSamples += plans.at(s).skippedSamples;
    }

    const QString storeKey = allowCache ? persistKey : makeEphemeralKey("gbus");
    const QString dbcPath = (cfg.bus == ProtocolBusKind::Can && cfg.can.enableDbc) ? cfg.can.dbcFilePath : QString();
    auto store = std::make_shared<BusDecodeStore>();
    if (!store->beginStreaming(storeKey, int(cfg.bus), sr, baseTimeMs,
                               int(cfg.radix()), cfg.formatFlags(), dbcPath)) {
        res.summaryNote = QStringLiteral("无法创建总线解码分页缓存文件");
        return res;
    }
    if (onStoreReady) onStoreReady(store);

    if (totalActiveSamples == 0) {
        const double elapsed = double(totalTimer.elapsed());
        store->flushProgress(totalRecordSamples, totalSkippedSamples, totalRecordSamples);
        const QString note = formatSummaryString(elapsed, totalRecordSamples, totalSkippedSamples, false, false, 1);
        if (allowCache) store->finalizeAndPersist(note, elapsed);
        else            store->markPartialFinished(note, elapsed);
        res.store = store;
        res.summaryNote = note;
        return res;
    }

    int wantedChs[2] = {chA, chB};
    const int wantedCount = (chB >= 0) ? 2 : 1;
    const double scA = effectiveScale(scaling[size_t(chA)]);
    const double offA = scaling[size_t(chA)].offset;
    const double scB = (chB >= 0) ? effectiveScale(scaling[size_t(chB)]) : 0.0;
    const double offB = (chB >= 0) ? scaling[size_t(chB)].offset : 0.0;

    double estBitrate = 100000.0;
    if (cfg.bus == ProtocolBusKind::Can) estBitrate = qMax(5000, cfg.can.bitrate);
    else if (cfg.bus == ProtocolBusKind::Arinc429) estBitrate = qMax(1000, cfg.a429.bitrate);
    else if (cfg.bus == ProtocolBusKind::Mil1553) estBitrate = qMax(100000, cfg.m1553.bitrate);
    const double spb = qMax(2.0, sr / estBitrate);
    const int overlapPts = qBound(4096, int(std::ceil(spb * 800.0)), 65536);
    constexpr int kChunkTriggerPts = 262144;

    QVector<double> winA, winB;
    winA.reserve(kChunkTriggerPts + overlapPts + 16384);
    if (wantedCount == 2) winB.reserve(kChunkTriggerPts + overlapPts + 16384);
    quint64 winStartGlobal = 0;
    bool hasWin = false;
    quint64 committedUpToSample = 0;

    std::vector<CompactBusFrame> batch;
    batch.reserve(2048);

    auto flushWindow = [&](bool isFinalWindow) {
        if (!hasWin || winA.size() < 8) {
            winA.clear();
            winB.clear();
            hasWin = false;
            return;
        }
        BusDecodeResult sub;
        switch (cfg.bus) {
        case ProtocolBusKind::I2c:
            sub = BusProtocolDecoders::decodeI2c(cfg.i2c, sr, 0.0, winA, winB);
            break;
        case ProtocolBusKind::Can:
            sub = BusProtocolDecoders::decodeCan(cfg.can, sr, 0.0, winA, winB);
            break;
        case ProtocolBusKind::Arinc429:
            sub = BusProtocolDecoders::decodeArinc429(cfg.a429, sr, 0.0, winA, winB);
            break;
        case ProtocolBusKind::Mil1553:
            sub = BusProtocolDecoders::decodeMil1553(cfg.m1553, sr, 0.0, winA, winB);
            break;
        default:
            break;
        }
        if (sub.overviewTooCoarse) {
            res.overviewTooCoarse = true;
            res.summaryNote = sub.summaryNote;
        }
        const quint64 winEndGlobal = winStartGlobal + quint64(winA.size());
        const quint64 safeEndLimit = isFinalWindow
            ? winEndGlobal
            : ((winEndGlobal > quint64(overlapPts / 2)) ? (winEndGlobal - quint64(overlapPts / 2)) : 0ULL);

        batch.clear();
        for (int i = 0; i < sub.frames.size(); ++i) {
            BusDecodedFrame f = sub.frames.at(i);
            f.startSample += winStartGlobal;
            f.endSample += winStartGlobal;
            if (f.startSample < committedUpToSample)
                continue;
            if (!isFinalWindow && f.endSample > safeEndLimit)
                break;
            batch.push_back(BusProtocolDecoders::packBusFrameToCompact(cfg.bus, f));
            committedUpToSample = f.endSample;
        }
        if (!batch.empty())
            store->appendFrames(batch.data(), quint64(batch.size()));

        if (isFinalWindow) {
            winA.clear();
            winB.clear();
            hasWin = false;
        } else if (winA.size() > overlapPts) {
            const int drop = winA.size() - overlapPts;
            winA.remove(0, drop);
            if (wantedCount == 2) winB.remove(0, drop);
            winStartGlobal += quint64(drop);
            if (committedUpToSample < winStartGlobal)
                committedUpToSample = winStartGlobal;
        }
    };

    SegmentReadScratch scratch;
    std::atomic<quint64> bytesReadAcc{0};
    quint64 activeScanned = 0;
    qint64 lastProgMs = -1000;

    for (int s = 0; s < record.segments.size(); ++s) {
        if (isCancelled(cancel)) break;
        const SmbReplaySegment &seg = record.segments.at(s);
        const SegmentPlan &pl = plans.at(s);
        if (pl.spans.isEmpty()) continue;

        streamSegmentActiveSpans(
            seg, wantedChs, wantedCount, pl.spans, isNet, scratch, cancel, bytesReadAcc,
            [&](quint64 sliceFirstGlobal, int slicePts, const qint16 *const *ptrs) {
                if (slicePts <= 0 || !ptrs[0]) return;
                if (hasWin && sliceFirstGlobal != winStartGlobal + quint64(winA.size())) {
                    // 跳过空闲区间出现不连续断点：先完结前一段活跃窗
                    flushWindow(true);
                }
                if (!hasWin) {
                    winStartGlobal = sliceFirstGlobal;
                    hasWin = true;
                }
                const int oldSz = winA.size();
                winA.resize(oldSz + slicePts);
                ScopeSimd::convertI16ToDouble(ptrs[0], winA.data() + oldSz, slicePts, scA, offA);
                if (wantedCount == 2 && ptrs[1]) {
                    winB.resize(oldSz + slicePts);
                    ScopeSimd::convertI16ToDouble(ptrs[1], winB.data() + oldSz, slicePts, scB, offB);
                }
                activeScanned += quint64(slicePts);
                if (winA.size() >= kChunkTriggerPts + overlapPts)
                    flushWindow(false);

                const qint64 nowMs = totalTimer.elapsed();
                if (onProgress && (nowMs - lastProgMs >= kProgressIntervalMs)) {
                    lastProgMs = nowMs;
                    store->flushProgress(qMin(totalRecordSamples, activeScanned + totalSkippedSamples),
                                         totalSkippedSamples, totalRecordSamples);
                    SerialDecoder::FullDecodeProgressInfo pi;
                    pi.percent = qBound(2, int((activeScanned * 98ULL) / qMax<quint64>(1ULL, totalActiveSamples)), 99);
                    pi.scannedSamples = activeScanned;
                    pi.totalSamples = totalRecordSamples;
                    pi.skippedIdleSamples = totalSkippedSamples;
                    pi.bytesRead = bytesReadAcc.load(std::memory_order_relaxed);
                    pi.decodedItems = store->frameCount();
                    pi.throughputMBs = (nowMs > 0) ? (double(pi.bytesRead) / (1024.0 * 1024.0) / (double(nowMs) * 1e-3)) : 0.0;
                    pi.stageText = QStringLiteral("全记录 %1 解码中 (%2 帧)")
                        .arg(BusProtocolDecoders::busDisplayName(cfg.bus)).arg(pi.decodedItems);
                    onProgress(pi);
                }
            });
    }
    if (!isCancelled(cancel))
        flushWindow(true);

    const bool cancelled = isCancelled(cancel);
    const double elapsed = double(totalTimer.elapsed());
    const QString note = res.overviewTooCoarse
        ? res.summaryNote
        : formatSummaryString(elapsed, totalRecordSamples, totalSkippedSamples, cancelled, false, 1);
    store->flushProgress(cancelled ? qMin(totalRecordSamples, activeScanned + totalSkippedSamples)
                                   : totalRecordSamples,
                         totalSkippedSamples, totalRecordSamples);
    if (!cancelled && allowCache && !res.overviewTooCoarse)
        store->finalizeAndPersist(note, elapsed);
    else
        store->markPartialFinished(note, elapsed);

    res.store = store;
    res.partial = cancelled;
    res.summaryNote = note;
    if (!cancelled)
        materializeGenericBusLegacyVectors(res);
    return res;
}

} // namespace SmbProtocolEngine
