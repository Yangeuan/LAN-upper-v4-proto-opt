#include "local_v2_recorder.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QtEndian>
#include <algorithm>
#include <chrono>
#include <cstring>

namespace {
constexpr uint32_t kTimeSourceLocalRtc = 0u;
constexpr uint32_t kSegFlagTimeValid   = 0x10u;
constexpr uint32_t kSegFlagTaiScale    = 0x20u;
constexpr uint32_t kLocalRtcUncertaintyNs = 5000000u; // 5 ms

void encodeSegmentHeaderV2(uchar out[64], uint32_t flags, uint32_t segIdx, uint64_t recordId,
                           uint32_t channelMask, uint32_t sampleRateHz, uint64_t firstPoint,
                           uint32_t pointCount, uint32_t syncUncNs, int64_t firstTaiNs, int64_t lastTaiNs)
{
    std::memset(out, 0, 64);
    std::memcpy(out, "WD22", 4);
    qToLittleEndian<quint16>(2u, out + 4);
    qToLittleEndian<quint16>(64u, out + 6);
    qToLittleEndian<quint32>(flags, out + 8);
    qToLittleEndian<quint32>(segIdx, out + 12);
    qToLittleEndian<quint64>(recordId, out + 16);
    qToLittleEndian<quint32>(channelMask, out + 24);
    qToLittleEndian<quint32>(sampleRateHz, out + 28);
    qToLittleEndian<quint64>(firstPoint, out + 32);
    qToLittleEndian<quint32>(pointCount, out + 40);
    qToLittleEndian<quint32>(syncUncNs, out + 44);
    qToLittleEndian<qint64>(firstTaiNs, out + 48);
    qToLittleEndian<qint64>(lastTaiNs, out + 56);
}

QString trigEdgeName(uint8_t edge)
{
    switch (edge) {
    case FRAME_TRIG_EDGE_FALLING:   return QStringLiteral("falling");
    case FRAME_TRIG_EDGE_RISING:    return QStringLiteral("rising");
    case FRAME_TRIG_EDGE_NEG_PULSE: return QStringLiteral("neg_pulse");
    case FRAME_TRIG_EDGE_POS_PULSE: return QStringLiteral("pos_pulse");
    default:                        return QStringLiteral("none");
    }
}

uint32_t popcount32(uint32_t x)
{
    uint32_t c = 0;
    while (x) {
        x &= (x - 1u);
        ++c;
    }
    return c;
}
} // namespace

LocalV2Recorder::LocalV2Recorder() = default;

LocalV2Recorder::~LocalV2Recorder()
{
    abort();
}

int64_t LocalV2Recorder::currentTaiEpochNs()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const int64_t utcNs = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    return utcNs + kTaiMinusUtcSec * 1000000000LL;
}

QString LocalV2Recorder::taiToUtcIso(int64_t taiEpochNs)
{
    const int64_t utcNs = taiEpochNs - kTaiMinusUtcSec * 1000000000LL;
    const int64_t sec = utcNs >= 0 ? (utcNs / 1000000000LL) : ((utcNs - 999999999LL) / 1000000000LL);
    const int64_t ns  = utcNs - sec * 1000000000LL;
    const QDateTime dt = QDateTime::fromSecsSinceEpoch(sec, Qt::UTC);
    return QStringLiteral("%1.%2Z")
        .arg(dt.toString(QStringLiteral("yyyy-MM-ddTHH:mm:ss")))
        .arg(ns, 9, 10, QLatin1Char('0'));
}

uint64_t LocalV2Recorder::allocateNextRecordId(const QString &rootDir)
{
    uint64_t maxId = 0;
    QDir dir(rootDir);
    if (dir.exists()) {
        const QStringList entries = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString &name : entries) {
            bool ok = false;
            const qulonglong id = name.toULongLong(&ok);
            if (ok && id > maxId) maxId = uint64_t(id);
        }
    }
    return maxId + 1u;
}

bool LocalV2Recorder::open(const LocalRecordOpenConfig &cfg, QString *errOut)
{
    abort();
    if (cfg.rootDir.trimmed().isEmpty() || !cfg.channelMask || !cfg.sampleRateHz) {
        if (errOut) *errOut = QStringLiteral("本地录盘参数无效");
        return false;
    }

    QDir root(cfg.rootDir);
    if (!root.exists() && !root.mkpath(QStringLiteral("."))) {
        if (errOut) *errOut = QStringLiteral("无法创建本地录盘根目录：%1").arg(cfg.rootDir);
        return false;
    }

    m_cfg = cfg;
    m_chCount = popcount32(cfg.channelMask);
    m_recordId = allocateNextRecordId(cfg.rootDir);
    m_recordDir = root.filePath(QString::number(m_recordId));
    if (!QDir().mkpath(m_recordDir)) {
        if (errOut) *errOut = QStringLiteral("无法创建记录目录：%1").arg(m_recordDir);
        return false;
    }

    m_startTaiNs = currentTaiEpochNs();
    m_startMonoNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    m_firstAnchorTaiNs = -1;
    m_firstAnchorSample = 0;
    m_lastAnchorTaiNs = -1;
    m_lastAnchorSample = 0;

    m_segIndex = 0;
    m_segFirstPoint = 0;
    m_segPoints = 0;
    m_segBytes = 0;
    m_bucketFill = 0;
    m_segOvw.assign(m_chCount, {});
    m_bucketMin.assign(m_chCount, 0);
    m_bucketMax.assign(m_chCount, 0);

    m_writerError.store(false);
    m_writtenPoints.store(0);
    m_writtenBytes.store(0);
    m_completedSegments.store(0);
    m_completedRounds.store(0);
    m_queueStalls.store(0);

    if (!writeRecordJson(0.0, false)) {
        if (errOut) *errOut = QStringLiteral("写入 record.json 失败");
        return false;
    }

    m_anchorFile.setFileName(QDir(m_recordDir).filePath(QStringLiteral("time_anchors.csv")));
    if (m_anchorFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        m_anchorFile.write("sample_index,epoch_ns,mono_ns,uncertainty_ns,source\n");
        appendTimeAnchor(0u, m_startTaiNs, m_startMonoNs);
    }

    m_asyncEnabled = (cfg.acqMode == 1 && !cfg.triggerRun);
    m_stopRequested = false;
    m_open.store(true);

    if (m_asyncEnabled) {
        m_writerThread = std::thread(&LocalV2Recorder::writerThreadLoop, this);
    }
    return true;
}

bool LocalV2Recorder::pushBlock(std::vector<int16_t> &&planarSamples, uint32_t pointsPerCh,
                                int64_t endTaiEpochNs, int64_t monoNs)
{
    if (!m_open.load() || !pointsPerCh || m_cfg.triggerRun) return false;
    if (planarSamples.size() < size_t(m_chCount) * pointsPerCh) return false;

    if (!m_asyncEnabled) {
        return writeBlockSync(planarSamples.data(), pointsPerCh, endTaiEpochNs, monoNs);
    }

    QMutexLocker locker(&m_queueMutex);
    while (m_queue.size() >= kMaxQueuedBlocks && !m_stopRequested && !m_writerError.load()) {
        m_queueStalls.fetch_add(1u);
        m_queueCond.wait(&m_queueMutex, 5);
    }
    if (m_stopRequested || m_writerError.load()) return false;
    QueuedBlock blk;
    blk.planar = std::move(planarSamples);
    blk.points = pointsPerCh;
    blk.endTaiNs = endTaiEpochNs;
    blk.monoNs = monoNs;
    m_queue.push_back(std::move(blk));
    m_queueCond.wakeOne();
    return true;
}

void LocalV2Recorder::writerThreadLoop()
{
    while (true) {
        QueuedBlock blk;
        {
            QMutexLocker locker(&m_queueMutex);
            while (m_queue.empty() && !m_stopRequested) {
                m_queueCond.wait(&m_queueMutex, 25);
            }
            if (m_queue.empty() && m_stopRequested) break;
            if (m_queue.empty()) continue;
            blk = std::move(m_queue.front());
            m_queue.pop_front();
            m_queueCond.wakeAll();
        }
        if (!writeBlockSync(blk.planar.data(), blk.points, blk.endTaiNs, blk.monoNs)) {
            m_writerError.store(true);
            QMutexLocker locker(&m_queueMutex);
            m_queue.clear();
            m_queueCond.wakeAll();
            break;
        }
    }
}

bool LocalV2Recorder::openNewSegment(uint64_t firstPoint, int64_t firstTaiNs)
{
    m_segPath = QDir(m_recordDir).filePath(
        QStringLiteral("seg-%1.bin").arg(m_segIndex, 8, 10, QLatin1Char('0')));
    m_segFile.setFileName(m_segPath);
    if (!m_segFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;

    uchar hdr[64];
    const uint32_t flags = kTimeSourceLocalRtc | kSegFlagTimeValid | kSegFlagTaiScale;
    encodeSegmentHeaderV2(hdr, flags, m_segIndex, m_recordId, m_cfg.channelMask,
                          m_cfg.sampleRateHz, firstPoint, 0u, kLocalRtcUncertaintyNs,
                          firstTaiNs, firstTaiNs);
    if (m_segFile.write(reinterpret_cast<const char *>(hdr), 64) != 64) {
        m_segFile.close();
        return false;
    }

    m_segFirstPoint = firstPoint;
    m_segPoints = 0;
    m_segBytes = 64u;
    m_segFirstTaiNs = firstTaiNs;
    m_segLastTaiNs = firstTaiNs;
    m_bucketFill = 0;
    for (auto &v : m_segOvw) v.clear();
    return true;
}

bool LocalV2Recorder::closeCurrentSegment()
{
    if (!m_segFile.isOpen()) return true;

    if (m_bucketFill > 0) {
        for (uint32_t slot = 0; slot < m_chCount; ++slot) {
            m_segOvw[slot].push_back(m_bucketMin[slot]);
            m_segOvw[slot].push_back(m_bucketMax[slot]);
        }
        m_bucketFill = 0;
    }

    uchar hdr[64];
    const uint32_t flags = kTimeSourceLocalRtc | kSegFlagTimeValid | kSegFlagTaiScale;
    encodeSegmentHeaderV2(hdr, flags, m_segIndex, m_recordId, m_cfg.channelMask,
                          m_cfg.sampleRateHz, m_segFirstPoint, m_segPoints,
                          kLocalRtcUncertaintyNs, m_segFirstTaiNs, m_segLastTaiNs);
    if (!m_segFile.seek(0) || m_segFile.write(reinterpret_cast<const char *>(hdr), 64) != 64) {
        m_segFile.close();
        return false;
    }
    m_segFile.flush();
    m_segFile.close();

    // 同步写出配套 .ovw 缩略图，使回放与百 GB 协议解码立刻享受 0 字节空闲剪枝
    if (m_segPoints > 0) {
        const QString ovwPath = QDir(m_recordDir).filePath(
            QStringLiteral("seg-%1.ovw").arg(m_segIndex, 8, 10, QLatin1Char('0')));
        writeOverviewFile(ovwPath, m_segIndex, m_segFirstPoint, m_segPoints, m_segOvw);
    }

    ++m_segIndex;
    m_completedSegments.store(m_segIndex);
    return true;
}

bool LocalV2Recorder::writeBlockSync(const int16_t *planar, uint32_t points, int64_t endTaiNs, int64_t monoNs)
{
    const uint64_t curTotal = m_writtenPoints.load();
    const double blockDurNs = double(points) * 1e9 / double(m_cfg.sampleRateHz);
    const int64_t firstTaiNs = endTaiNs - int64_t(blockDurNs);

    if (!m_segFile.isOpen()) {
        if (!openNewSegment(curTotal, firstTaiNs)) return false;
    }

    uchar lenBuf[4];
    qToLittleEndian<quint32>(points, lenBuf);
    const qint64 payloadBytes = qint64(m_chCount) * qint64(points) * 2;
    if (m_segFile.write(reinterpret_cast<const char *>(lenBuf), 4) != 4 ||
        m_segFile.write(reinterpret_cast<const char *>(planar), payloadBytes) != payloadBytes) {
        return false;
    }

    // 增量更新 256 点/桶 min/max 缩略图
    uint32_t offset = 0;
    while (offset < points) {
        const uint32_t take = std::min(points - offset, kOvwBucketPoints - m_bucketFill);
        for (uint32_t slot = 0; slot < m_chCount; ++slot) {
            const int16_t *chPtr = planar + size_t(slot) * points + offset;
            int16_t mn = (m_bucketFill == 0) ? chPtr[0] : m_bucketMin[slot];
            int16_t mx = (m_bucketFill == 0) ? chPtr[0] : m_bucketMax[slot];
            for (uint32_t i = 0; i < take; ++i) {
                const int16_t v = chPtr[i];
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
            m_bucketMin[slot] = mn;
            m_bucketMax[slot] = mx;
        }
        m_bucketFill += take;
        offset += take;
        if (m_bucketFill == kOvwBucketPoints) {
            for (uint32_t slot = 0; slot < m_chCount; ++slot) {
                m_segOvw[slot].push_back(m_bucketMin[slot]);
                m_segOvw[slot].push_back(m_bucketMax[slot]);
            }
            m_bucketFill = 0;
        }
    }

    m_segPoints += points;
    m_segBytes += uint64_t(4 + payloadBytes);
    m_segLastTaiNs = endTaiNs;

    const uint64_t newTotal = curTotal + points;
    m_writtenPoints.store(newTotal);
    m_writtenBytes.fetch_add(uint64_t(4 + payloadBytes));

    if (m_segBytes >= kMaxSegmentBytes) {
        appendTimeAnchor(newTotal, endTaiNs, monoNs);
        if (!closeCurrentSegment()) return false;
    }
    return true;
}

bool LocalV2Recorder::writeTriggerRound(const int16_t *planarSamples, uint32_t pointsPerCh,
                                        uint8_t triggerEvent, int64_t triggerTaiEpochNs,
                                        int64_t monoNs, uint32_t *outRoundIndex, QString *errOut)
{
    if (!m_open.load() || !m_cfg.triggerRun || !planarSamples || !pointsPerCh) {
        if (errOut) *errOut = QStringLiteral("重复触发录盘未就绪");
        return false;
    }

    const uint32_t roundIdx = m_completedRounds.load() + 1u;
    const QString roundDir = QDir(m_recordDir).filePath(
        QStringLiteral("round-%1").arg(roundIdx, 8, 10, QLatin1Char('0')));
    if (!QDir().mkpath(roundDir)) {
        if (errOut) *errOut = QStringLiteral("无法创建轮次目录：%1").arg(roundDir);
        return false;
    }

    const double preNs = double(m_cfg.triggerPoint) * 1e9 / double(m_cfg.sampleRateHz);
    const double totalNs = double(pointsPerCh) * 1e9 / double(m_cfg.sampleRateHz);
    const int64_t firstTaiNs = triggerTaiEpochNs - int64_t(preNs);
    const int64_t lastTaiNs  = firstTaiNs + int64_t(totalNs);

    // 1. seg-00000000.bin
    const QString segPath = QDir(roundDir).filePath(QStringLiteral("seg-00000000.bin"));
    QFile segFile(segPath);
    if (!segFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errOut) *errOut = QStringLiteral("无法创建轮次分段文件");
        return false;
    }
    uchar hdr[64];
    const uint32_t flags = kTimeSourceLocalRtc | kSegFlagTimeValid | kSegFlagTaiScale;
    encodeSegmentHeaderV2(hdr, flags, 0u, m_recordId, m_cfg.channelMask, m_cfg.sampleRateHz,
                          0u, pointsPerCh, kLocalRtcUncertaintyNs, firstTaiNs, lastTaiNs);
    uchar lenBuf[4];
    qToLittleEndian<quint32>(pointsPerCh, lenBuf);
    const qint64 payloadBytes = qint64(m_chCount) * qint64(pointsPerCh) * 2;
    if (segFile.write(reinterpret_cast<const char *>(hdr), 64) != 64 ||
        segFile.write(reinterpret_cast<const char *>(lenBuf), 4) != 4 ||
        segFile.write(reinterpret_cast<const char *>(planarSamples), payloadBytes) != payloadBytes) {
        segFile.close();
        if (errOut) *errOut = QStringLiteral("写入轮次波形数据失败");
        return false;
    }
    segFile.flush();
    segFile.close();

    // 2. seg-00000000.ovw
    const uint32_t bucketCnt = (pointsPerCh + kOvwBucketPoints - 1u) / kOvwBucketPoints;
    std::vector<std::vector<int16_t>> ovw(m_chCount);
    for (uint32_t slot = 0; slot < m_chCount; ++slot) {
        ovw[slot].reserve(size_t(bucketCnt) * 2u);
        const int16_t *chPtr = planarSamples + size_t(slot) * pointsPerCh;
        for (uint32_t b = 0; b < bucketCnt; ++b) {
            const uint32_t s = b * kOvwBucketPoints;
            const uint32_t e = std::min(pointsPerCh, s + kOvwBucketPoints);
            int16_t mn = chPtr[s];
            int16_t mx = chPtr[s];
            for (uint32_t i = s + 1u; i < e; ++i) {
                if (chPtr[i] < mn) mn = chPtr[i];
                if (chPtr[i] > mx) mx = chPtr[i];
            }
            ovw[slot].push_back(mn);
            ovw[slot].push_back(mx);
        }
    }
    writeOverviewFile(QDir(roundDir).filePath(QStringLiteral("seg-00000000.ovw")),
                      0u, 0u, pointsPerCh, ovw);

    // 3. round.json
    {
        QJsonObject obj;
        obj.insert(QStringLiteral("round"), int(roundIdx));
        obj.insert(QStringLiteral("trigger_epoch_ns"), qint64(triggerTaiEpochNs));
        obj.insert(QStringLiteral("trigger_iso"), taiToUtcIso(triggerTaiEpochNs));
        obj.insert(QStringLiteral("trigger_point"), qint64(m_cfg.triggerPoint));
        obj.insert(QStringLiteral("trigger_event"), int(triggerEvent));
        obj.insert(QStringLiteral("points_per_channel"), int(pointsPerCh));
        obj.insert(QStringLiteral("time_source"), QStringLiteral("local_rtc"));
        obj.insert(QStringLiteral("sync_uncertainty_ns"), int(kLocalRtcUncertaintyNs));
        QSaveFile jf(QDir(roundDir).filePath(QStringLiteral("round.json")));
        if (jf.open(QIODevice::WriteOnly)) {
            jf.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
            jf.commit();
        }
    }

    // 4. trigger.event + record.end + rounds.done
    writeTriggerEventFile(QDir(roundDir).filePath(QStringLiteral("trigger.event")), triggerEvent);
    writeEndFile(QDir(roundDir).filePath(QStringLiteral("record.end")),
                 m_recordId, FRAME_STATUS_OK, 1u, pointsPerCh);
    writeRoundsDoneFile(m_recordDir, roundIdx);

    appendTimeAnchor(m_writtenPoints.load() + pointsPerCh, triggerTaiEpochNs, monoNs);
    m_completedRounds.store(roundIdx);
    m_writtenPoints.fetch_add(pointsPerCh);
    m_writtenBytes.fetch_add(uint64_t(68 + payloadBytes));
    if (outRoundIndex) *outRoundIndex = roundIdx;
    return true;
}

bool LocalV2Recorder::finish(int32_t status, uint8_t singleTriggerEvent)
{
    if (!m_open.exchange(false)) return true;

    if (m_asyncEnabled && m_writerThread.joinable()) {
        {
            QMutexLocker locker(&m_queueMutex);
            m_stopRequested = true;
            m_queueCond.wakeAll();
        }
        m_writerThread.join();
    }

    bool ok = !m_writerError.load();
    if (!m_cfg.triggerRun) {
        if (m_segFile.isOpen()) {
            const int64_t endMonoNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            appendTimeAnchor(m_writtenPoints.load(), m_segLastTaiNs, endMonoNs);
            if (!closeCurrentSegment()) ok = false;
        }
        if (singleTriggerEvent != 0) {
            writeTriggerEventFile(QDir(m_recordDir).filePath(QStringLiteral("trigger.event")), singleTriggerEvent);
        }
    }

    if (m_anchorFile.isOpen()) {
        m_anchorFile.flush();
        m_anchorFile.close();
    }

    // 若时间跨度 >= 0.1s 则原子回写实际拟合采样率
    if (m_firstAnchorTaiNs > 0 && m_lastAnchorTaiNs > m_firstAnchorTaiNs &&
        m_lastAnchorSample > m_firstAnchorSample) {
        const double spanSec = double(m_lastAnchorTaiNs - m_firstAnchorTaiNs) * 1e-9;
        if (spanSec >= 0.1) {
            const double actualRate = double(m_lastAnchorSample - m_firstAnchorSample) / spanSec;
            writeRecordJson(actualRate, true);
        }
    }

    const uint32_t finalCount = m_cfg.triggerRun ? m_completedRounds.load() : m_completedSegments.load();
    const int32_t finalStatus = ok ? status : FRAME_STATUS_IO_ERROR;
    writeEndFile(QDir(m_recordDir).filePath(QStringLiteral("record.end")),
                 m_recordId, finalStatus, finalCount, m_writtenPoints.load());
    return ok;
}

void LocalV2Recorder::abort()
{
    if (m_open.exchange(false)) {
        if (m_asyncEnabled && m_writerThread.joinable()) {
            {
                QMutexLocker locker(&m_queueMutex);
                m_stopRequested = true;
                m_queue.clear();
                m_queueCond.wakeAll();
            }
            m_writerThread.join();
        }
    } else if (m_writerThread.joinable()) {
        {
            QMutexLocker locker(&m_queueMutex);
            m_stopRequested = true;
            m_queueCond.wakeAll();
        }
        m_writerThread.join();
    }
    if (m_segFile.isOpen()) m_segFile.close();
    if (m_anchorFile.isOpen()) m_anchorFile.close();
}

LocalRecordStatsSnapshot LocalV2Recorder::stats() const
{
    LocalRecordStatsSnapshot s;
    s.recordId = m_recordId;
    s.writtenPoints = m_writtenPoints.load();
    s.writtenBytes = m_writtenBytes.load();
    s.completedSegments = m_completedSegments.load();
    s.completedRounds = m_completedRounds.load();
    s.queueCapacity = uint32_t(kMaxQueuedBlocks);
    s.queueStalls = m_queueStalls.load();
    s.writerError = m_writerError.load();
    {
        QMutexLocker locker(&m_queueMutex);
        s.queueDepth = uint32_t(m_queue.size());
    }
    return s;
}

bool LocalV2Recorder::writeOverviewFile(const QString &path, uint32_t segIdx, uint64_t firstPoint,
                                        uint32_t pointCount,
                                        const std::vector<std::vector<int16_t>> &ovwPairs) const
{
    if (!pointCount || ovwPairs.size() != m_chCount) return false;
    const uint32_t bucketCnt = (pointCount + kOvwBucketPoints - 1u) / kOvwBucketPoints;
    for (uint32_t slot = 0; slot < m_chCount; ++slot) {
        if (ovwPairs[slot].size() != size_t(bucketCnt) * 2u) return false;
    }

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;

    uchar hdr[44];
    std::memset(hdr, 0, sizeof(hdr));
    std::memcpy(hdr, "WDOV", 4);
    qToLittleEndian<quint16>(1u, hdr + 4);
    qToLittleEndian<quint16>(44u, hdr + 6);
    qToLittleEndian<quint64>(m_recordId, hdr + 8);
    qToLittleEndian<quint32>(segIdx, hdr + 16);
    qToLittleEndian<quint32>(m_cfg.channelMask, hdr + 20);
    qToLittleEndian<quint64>(firstPoint, hdr + 24);
    qToLittleEndian<quint32>(pointCount, hdr + 32);
    qToLittleEndian<quint32>(kOvwBucketPoints, hdr + 36);
    qToLittleEndian<quint32>(bucketCnt, hdr + 40);
    if (f.write(reinterpret_cast<const char *>(hdr), 44) != 44) return false;

    const qint64 rowBytes = qint64(bucketCnt) * 2 * 2;
    for (uint32_t slot = 0; slot < m_chCount; ++slot) {
        if (f.write(reinterpret_cast<const char *>(ovwPairs[slot].data()), rowBytes) != rowBytes)
            return false;
    }
    f.flush();
    return true;
}

bool LocalV2Recorder::writeRecordJson(double actualRateHz, bool hasActualRate) const
{
    QJsonObject device;
    device.insert(QStringLiteral("device_id"), QStringLiteral("local-pcie"));
    device.insert(QStringLiteral("mac"), QStringLiteral("00:00:00:00:00:00"));
    device.insert(QStringLiteral("hostname"), QHostInfo::localHostName());
    device.insert(QStringLiteral("board_model"), m_cfg.boardModel);

    QJsonObject acq;
    acq.insert(QStringLiteral("acq_mode"), int(m_cfg.acqMode));
    acq.insert(QStringLiteral("trigger_run"), m_cfg.triggerRun);
    acq.insert(QStringLiteral("sample_rate_hz"), double(m_cfg.sampleRateHz));
    if (hasActualRate && actualRateHz > 0.0) {
        acq.insert(QStringLiteral("actual_sample_rate_hz"), actualRateHz);
    } else {
        acq.insert(QStringLiteral("actual_sample_rate_hz"), double(m_cfg.sampleRateHz));
    }
    acq.insert(QStringLiteral("channel_mask"), qint64(m_cfg.channelMask));
    acq.insert(QStringLiteral("card_range"), int(m_cfg.cardRange));
    if (m_cfg.acqMode == 0 && m_cfg.configuredPointsPerCh > 0) {
        acq.insert(QStringLiteral("configured_points_per_channel"), qint64(m_cfg.configuredPointsPerCh));
    } else {
        acq.insert(QStringLiteral("configured_points_per_channel"), QJsonValue::Null);
    }

    QJsonObject timeObj;
    timeObj.insert(QStringLiteral("time_scale"), QStringLiteral("TAI"));
    timeObj.insert(QStringLiteral("tai_minus_utc_s"), int(kTaiMinusUtcSec));
    timeObj.insert(QStringLiteral("start_epoch_ns"), qint64(m_startTaiNs));
    timeObj.insert(QStringLiteral("start_iso"), taiToUtcIso(m_startTaiNs));
    timeObj.insert(QStringLiteral("time_source"), QStringLiteral("local_rtc"));
    timeObj.insert(QStringLiteral("sync_uncertainty_ns"), int(kLocalRtcUncertaintyNs));

    QJsonArray chArr;
    for (const auto &ch : m_cfg.channels) {
        QJsonObject c;
        c.insert(QStringLiteral("ch"), int(ch.ch));
        c.insert(QStringLiteral("name"), ch.name.isEmpty() ? QStringLiteral("CH%1").arg(ch.ch) : ch.name);
        c.insert(QStringLiteral("range_code"), int(ch.rangeCode));
        c.insert(QStringLiteral("range_v"), ch.rangeV);
        c.insert(QStringLiteral("scale_v_per_lsb"), ch.scaleVPerLsb);
        c.insert(QStringLiteral("offset_v"), ch.offsetV);
        c.insert(QStringLiteral("coupling"), ch.coupling);
        c.insert(QStringLiteral("impedance_ohm"), int(ch.impedanceOhm));
        chArr.append(c);
    }

    QJsonObject root;
    root.insert(QStringLiteral("schema_version"), 2);
    root.insert(QStringLiteral("version"), 2);
    root.insert(QStringLiteral("record_id"), QString::number(m_recordId));
    root.insert(QStringLiteral("device"), device);
    root.insert(QStringLiteral("acquisition"), acq);
    root.insert(QStringLiteral("time"), timeObj);
    root.insert(QStringLiteral("channels"), chArr);

    if (m_cfg.hasTrigger) {
        QJsonObject trig;
        trig.insert(QStringLiteral("mode"), int(m_cfg.trigMode));
        trig.insert(QStringLiteral("channel"), int(m_cfg.trigChannel));
        trig.insert(QStringLiteral("edge"), trigEdgeName(m_cfg.trigEdge));
        trig.insert(QStringLiteral("edge_code"), int(m_cfg.trigEdge));
        trig.insert(QStringLiteral("level_v"), double(m_cfg.trigLevelUv) / 1e6);
        trig.insert(QStringLiteral("level_uv"), int(m_cfg.trigLevelUv));
        trig.insert(QStringLiteral("point"), qint64(m_cfg.triggerPoint));
        trig.insert(QStringLiteral("trigger_epoch_ns"), qint64(m_startTaiNs));
        trig.insert(QStringLiteral("trigger_iso"), taiToUtcIso(m_startTaiNs));
        root.insert(QStringLiteral("trigger"), trig);
    } else {
        root.insert(QStringLiteral("trigger"), QJsonValue::Null);
    }

    QSaveFile file(QDir(m_recordDir).filePath(QStringLiteral("record.json")));
    if (!file.open(QIODevice::WriteOnly)) return false;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    return file.commit();
}

void LocalV2Recorder::appendTimeAnchor(uint64_t sampleIndex, int64_t taiNs, int64_t monoNs)
{
    if (m_firstAnchorTaiNs < 0) {
        m_firstAnchorTaiNs = taiNs;
        m_firstAnchorSample = sampleIndex;
    }
    m_lastAnchorTaiNs = taiNs;
    m_lastAnchorSample = sampleIndex;

    if (!m_anchorFile.isOpen()) return;
    const QByteArray line = QStringLiteral("%1,%2,%3,%4,local_rtc\n")
        .arg(sampleIndex).arg(taiNs).arg(monoNs).arg(kLocalRtcUncertaintyNs).toUtf8();
    m_anchorFile.write(line);
    m_anchorFile.flush();
}

bool LocalV2Recorder::writeEndFile(const QString &path, uint64_t recordId, int32_t status,
                                   uint32_t count, uint64_t totalPoints)
{
    uchar buf[24];
    qToLittleEndian<quint64>(recordId, buf);
    qToLittleEndian<qint32>(status, buf + 8);
    qToLittleEndian<quint32>(count, buf + 12);
    qToLittleEndian<quint64>(totalPoints, buf + 16);
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    if (f.write(reinterpret_cast<const char *>(buf), 24) != 24) return false;
    return f.commit();
}

bool LocalV2Recorder::writeTriggerEventFile(const QString &path, uint8_t event)
{
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    const char b = char(event);
    if (f.write(&b, 1) != 1) return false;
    return f.commit();
}

bool LocalV2Recorder::writeRoundsDoneFile(const QString &dirPath, uint32_t completedRounds)
{
    uchar buf[4];
    qToLittleEndian<quint32>(completedRounds, buf);
    QSaveFile f(QDir(dirPath).filePath(QStringLiteral("rounds.done")));
    if (!f.open(QIODevice::WriteOnly)) return false;
    if (f.write(reinterpret_cast<const char *>(buf), 4) != 4) return false;
    return f.commit();
}
