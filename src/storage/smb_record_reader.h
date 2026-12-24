#ifndef SMB_RECORD_READER_H
#define SMB_RECORD_READER_H

#include "scope_dsp.h"
#include "voltageconverter.h"

#include <QDateTime>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVector>
#include <array>
#include <cmath>
#include <atomic>
#include <functional>
#include <memory>

struct SmbReadRequest {
    QString directory;
    quint64 recordId = 0;
    quint32 segmentIndex = 0;
    quint64 firstPoint = 0;
    quint32 channelMask = 0;
    quint32 previewMask = 0;
    quint32 sampleRate = 0;
    quint32 previewCapacity = 0;
    bool readEnd = true;
    bool endOnly = false;
    quint32 triggerRunPoints = 0;
    quint32 lastRound = 0;
    quint32 notifiedRound = 0;
};

struct SmbReadResult {
    QString error;
    bool hasEnd = false;
    qint32 status = 0;
    quint32 segmentCount = 0;
    quint64 totalPoints = 0;
    quint32 pointsInSegment = 0;
    quint32 round = 0;
    quint8 triggerEvent = 0;
    QVector<QVector<qint16>> channels;
};

SmbReadResult readSmbRecord(const SmbReadRequest &request);

// 原始导出与精确窗口最大读取点数；概览降采样视窗支持全记录任意跨度。
constexpr quint32 SmbReplayMaxWindowPoints = 1024u * 1024u;
constexpr quint32 SmbOverviewBucketPoints = 256u;
constexpr int SmbReplayDefaultTargetBuckets = 2048;

struct SmbOverviewCache;

struct SmbRecordInfo {
    QString directory;
    quint64 recordId = 0;
    QDateTime startUtc;
    quint32 sampleRate = 0;
    quint32 channelMask = 0;
    quint8 cardRange = 0;
    std::array<quint8, 32> rangeCodes{};
    bool finite = false;
    bool triggerRun = false;
    quint64 configuredPoints = 0;
    qint64 triggerPoint = 0;
    bool channelTrigger = false;
    int triggerChannel = -1;
    quint8 triggerEdge = 0;
    qint32 triggerLevelUv = 0;
    bool finalized = false;
    qint32 endStatus = 0;
    quint32 completedRounds = 0;
    quint32 fifoOverflows = 0;
    quint32 ringStalls = 0;
    quint32 fifoHwmPermille = 0;
    bool rateShortfall = false;

    // ---- 设备与绝对时标元数据 ----
    QString deviceId, deviceMac, deviceHostname, boardModel;
    double actualSampleRateHz = 0.0;
    QString timeScale;                 // "TAI" / "UTC"
    int taiMinusUtcS = 37;
    QString timeSource;                // ptp_hw / pc_sync / local_rtc / pps_hw
    quint32 syncUncertaintyNs = 0;
    qint64 startEpochNs = -1;          // 原始尺度；timeScale == "TAI" 时为 TAI ns
    QString startIso;
    qint64 triggerEpochNs = -1;
    QString triggerIso;
    std::array<double, 32> scaleVPerLsb{};
    std::array<double, 32> offsetV{};
    std::array<bool, 32> hasExplicitScale{};
    std::array<QString, 32> channelNames{};
    std::array<QString, 32> channelCoupling{};
    std::array<quint32, 32> channelImpedanceOhm{};

    SmbRecordInfo() { channelImpedanceOhm.fill(1000000u); }

    double nominalSampleRateHz() const { return double(sampleRate); }
    double effectiveSampleRateHz() const
    {
        return (actualSampleRateHz > 0.0 && std::isfinite(actualSampleRateHz))
                   ? actualSampleRateHz : double(sampleRate);
    }
    bool hasEffectiveRateShortfall() const
    {
        if (rateShortfall) return true;
        if (!finite && sampleRate > 0 && actualSampleRateHz > 0.0 && std::isfinite(actualSampleRateHz))
            return actualSampleRateHz < double(sampleRate) * 0.985;
        return false;
    }
    double channelScaleVPerLsb(int ch) const
    {
        if (ch >= 0 && ch < 32 && hasExplicitScale[size_t(ch)] && scaleVPerLsb[size_t(ch)] > 0.0)
            return scaleVPerLsb[size_t(ch)];
        const int c = qBound(0, ch, 31);
        return VoltageConverter::makeK(VoltageConverter::nominalRangeForCode(rangeCodes[size_t(c)]),
                                       1.0, cardRange);
    }
    double channelOffsetV(int ch) const
    {
        if (ch >= 0 && ch < 32 && hasExplicitScale[size_t(ch)]) return offsetV[size_t(ch)];
        return 0.0;
    }
    bool hasAbsoluteTime() const { return startEpochNs >= 0; }
    qint64 toUtcEpochNs(qint64 rawEpochNs) const
    {
        if (timeScale.compare(QLatin1String("TAI"), Qt::CaseInsensitive) == 0)
            return rawEpochNs - qint64(taiMinusUtcS) * 1000000000LL;
        return rawEpochNs;
    }
};

struct SmbTimeAnchor {
    quint64 sampleIndex = 0;
    qint64 epochNs = 0;            // 与 info.timeScale 同尺度（通常为 TAI ns）
    quint32 uncertaintyNs = 0;
    QString source;
};

struct SmbRoundMeta {
    bool valid = false;
    quint32 round = 0;
    qint64 triggerEpochNs = -1;
    QString triggerIso;
    qint64 triggerPoint = 0;
    int triggerEvent = 0;
    quint64 pointsPerChannel = 0;
    QString timeSource;
    quint32 syncUncertaintyNs = 0;
};

struct SmbReplaySegment {
    QString filePath;
    quint32 index = 0;
    quint64 firstPoint = 0;
    quint32 pointCount = 0;
    quint16 version = 1;
    quint32 flags = 0;
    quint32 syncUncertaintyNs = 0;
    qint64 firstPointEpochNs = -1;
    qint64 lastPointEpochNs = -1;
};

struct SmbReplayRecording {
    SmbRecordInfo info;
    QVector<SmbReplaySegment> segments;
    quint64 totalPoints = 0;
    QVector<quint32> rounds;
    quint32 round = 0;
    quint8 triggerEvent = 0;
    bool hasEnd = false;
    bool complete = false;
    QString warning;
    QString error;
    std::shared_ptr<SmbOverviewCache> overviewCache;
    QVector<SmbTimeAnchor> timeAnchors;   // 按 sampleIndex 升序去重
    SmbRoundMeta roundMeta;

    bool hasAbsoluteTime() const;
    qint64 samplePosToTaiEpochNs(double samplePos) const;
    qint64 sampleIndexToTaiEpochNs(quint64 sampleIndex) const;
    qint64 samplePosToUtcEpochNs(double samplePos) const;
    qint64 sampleIndexToUtcEpochNs(quint64 sampleIndex) const;
    // tMs == 0 对应的 UTC ns（无绝对时标返回 -1）
    qint64 baseUtcEpochNsForT0() const;
    // 原始尺度（record 的 time_scale）插值，失败返回 false
    bool samplePosToRawEpochNs(double samplePos, qint64 &rawEpochNs) const;
};

struct SmbRoundIndexLoadResult {
    QVector<SmbRoundMeta> rounds;
    bool fromIndexFile = false;      // 是否由 rounds.csv 单文件索引直接读取
    bool allMetadataLoaded = false;  // 是否已包含全部轮次的完整触发时间与事件元数据
};

SmbRoundMeta readSmbRoundMeta(const QString &recordDirectory, quint32 round);
bool readSmbRoundsIndex(const SmbRecordInfo &info, QVector<SmbRoundMeta> &outRounds,
                        const std::atomic_bool *cancel = nullptr);
SmbRoundIndexLoadResult loadSmbTriggerRoundList(const SmbRecordInfo &info,
                                                int eagerMetaThreshold = 64,
                                                const std::atomic_bool *cancel = nullptr);
SmbRoundIndexLoadResult buildSmbRoundsIndexFallback(
    const SmbRecordInfo &info,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(int done, int total)> &onProgress = nullptr);
QString smbLocalRoundIndexCacheDir();
void clearSmbLocalRoundIndexCache();
bool extractJsonInt64Field(const QByteArray &raw, const char *key, qint64 &out);
bool parseUtcIsoNs(const QString &iso, qint64 &outUtcNs);
QString formatUtcEpochNsIso(qint64 utcEpochNs);
QString formatUtcEpochNsClock(qint64 utcEpochNs, int fracDigits = 9, bool appendZ = false);
QString formatTimeSourceLabel(const QString &timeSource, quint32 syncUncertaintyNs);
QString formatUncertaintyNs(quint32 ns);

// ---- 全局显示时区（仅影响界面展示；底层存储/协议/TDMS/CSV UTC列始终保持纯 UTC/TAI） ----
constexpr int kDisplayTimeZoneSystemLocal = -100000;

struct DisplayTimeZonePreset {
    int offsetMinutes = 0;      // kDisplayTimeZoneSystemLocal 表示跟随系统时区
    const char *id = "";        // 持久化标识，如 "LOCAL" / "UTC" / "UTC+08:00"
    const char *menuLabel = ""; // 界面显示名称
};

const QVector<DisplayTimeZonePreset> &displayTimeZonePresets();
int displayTimeZoneSettingMinutes();
void setDisplayTimeZoneSettingMinutes(int offsetMinutes);
QString displayTimeZoneSettingId();
bool setDisplayTimeZoneById(const QString &id);

int effectiveDisplayTimeZoneOffsetMinutes(qint64 utcEpochNs = -1);
QString displayTimeZoneShortLabel(qint64 utcEpochNs = -1);
QString displayTimeZoneIsoSuffix(qint64 utcEpochNs = -1);
QString formatDisplayEpochNsIso(qint64 utcEpochNs);
QString formatDisplayEpochNsClock(qint64 utcEpochNs, int fracDigits = 9, bool appendTz = false);
QString formatDisplayDateTime(const QDateTime &utcDateTime, const QString &fmt);

struct SmbReplaySpan {
    quint64 firstPoint = 0;
    quint64 pointCount = 0;
    quint32 bucketPoints = 1; // 1 为原始样点；>1 为成对交替 [min0, max0, min1, max1, ...]
    QVector<QVector<qint16>> channels;
};

struct SmbReplayWindow {
    QVector<SmbReplaySpan> spans;
    QString warning;
    bool cancelled = false;
    bool incompleteOverview = false;
    int cachedSegments = 0;
    int totalSegments = 0;
};

struct SmbChannelMeasurement {
    quint64 points = 0;
    quint64 statPoints = 0;
    qint16 minimum = 0, maximum = 0;
    qint64 sum = 0;
    quint64 sumSquares = 0;
    double frequency = 0;
    bool overviewFast = false;
};

struct SmbStorageInfo {
    bool valid = false;
    quint64 totalBytes = 0;
    quint64 usedBytes = 0;
    quint64 freeBytes = 0;
    quint64 reserveBytes = 0;
    quint64 usableBytes = 0;
    QDateTime updatedUtc;
    QString shareRoot;
    QString error;
};

struct SmbShareEntry {
    QString name;
    QString uncPath;
    QString comment;
    bool isPreferred = false;
};
Q_DECLARE_METATYPE(SmbShareEntry)

struct SmbShareListResult {
    QString host;
    QVector<SmbShareEntry> shares;
    QString error;
};
Q_DECLARE_METATYPE(SmbShareListResult)

struct SmbDownloadProgress {
    int recordIndex = 0;
    int recordCount = 0;
    quint64 currentRecordId = 0;
    quint64 copiedBytes = 0;
    quint64 totalBytes = 0;
    QString currentFile;
};

struct SmbDownloadResult {
    int succeededCount = 0;
    int failedCount = 0;
    bool cancelled = false;
    QString destinationRoot;
    QStringList downloadedDirs;
    QStringList errors;
};
Q_DECLARE_METATYPE(SmbDownloadResult)

struct StandaloneSegmentData {
    quint32 sampleRate = 0;
    quint32 channelMask = 0;
    quint32 pointCount = 0;
    QVector<QVector<qint16>> channels;
    QString error;
    bool truncated = false;
};

SmbStorageInfo readSmbStorageInfo(const QString &root);
QString formatStorageBytes(quint64 bytes);
SmbShareListResult listRemoteSmbShares(const QString &host);

QVector<SmbRecordInfo> listSmbRecords(const QString &root, QString *error = nullptr);
QVector<quint32> listSmbTriggerRounds(const SmbRecordInfo &info);
SmbReplayRecording openSmbReplay(const SmbRecordInfo &info, quint32 round = 0,
                                 const std::atomic_bool *cancel = nullptr);
quint64 smbOverviewProbeCount(const SmbReplayRecording &record);
SmbReplayWindow readSmbReplayWindow(const SmbReplayRecording &record, quint64 firstPoint,
                                    quint64 endPoint, quint32 visibleMask,
                                    int targetBuckets = 0,
                                    const std::atomic_bool *cancel = nullptr,
                                    int maxUncachedBudgetSegments = 0);
QVector<SmbChannelMeasurement> measureSmbRange(const SmbReplayRecording &record,
    quint64 first, quint64 end, quint32 mask, const std::atomic_bool *cancel = nullptr);
QString exportSmbCapture(const SmbReplayRecording &record, const QString &path);
QString exportSmbRange(const SmbReplayRecording &record, const QString &path,
                       quint64 first, quint64 end, quint32 mask);
QString exportSmbRangeCsv(const SmbReplayRecording &record, const QString &path,
                          quint64 first, quint64 end, quint32 mask,
                          bool includeAbsoluteTime = false);
QString exportSmbRangeTdms(const SmbReplayRecording &record, const QString &path,
                          quint64 first, quint64 end, quint32 mask,
                          const std::atomic_bool *cancel = nullptr,
                          const std::function<void(int percent, quint64 donePoints, quint64 totalPoints)> &progressCb = {});
QString streamSmbRawSegments(
    const SmbReplayRecording &record,
    quint32 channelMask,
    const std::atomic_bool *cancel,
    const std::function<bool(quint64 firstPoint, const QVector<QVector<qint16>> &channels,
                             int segIdx, int segCount)> &onSegment);

// 读取单段 .ovw 侧车（优先内存缓存 -> 同目录 .ovw -> 本机 ovw_cache），仅读取 wantedMask 通道行
bool readSegmentOverviewChannels(
    const SmbReplayRecording &record,
    const SmbReplaySegment &seg,
    quint32 wantedMask,
    quint32 &outBucketPoints,
    quint32 &outBucketCount,
    QVector<QVector<qint16>> &outMinMaxPairs);

// 交互式回放 I/O 活跃提示（供后台全记录解码在 SMB 网络下短暂退让）
void notifyInteractiveReplayIoActivity();
qint64 msSinceLastInteractiveReplayIo();
SmbDownloadResult downloadSmbRecords(
    const QVector<SmbRecordInfo> &records,
    const QString &destinationRoot,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(const SmbDownloadProgress &)> &onProgress = nullptr);
StandaloneSegmentData readStandaloneSegmentFile(const QString &filePath);

// 存储记录通道自定义名称持久化（优先读写 <recordDir>/channel_names.json，同时按 recordId 缓存至本机兜底）
bool readSmbDirectoryChannelNames(const QString &directory, std::array<QString, 32> &outNames);
void loadSmbRecordChannelNames(SmbRecordInfo &info);
bool saveSmbRecordChannelNames(const QString &recordDir, quint64 recordId,
                               const std::array<QString, 32> &names,
                               QString *errorOut = nullptr,
                               bool *savedToDirOut = nullptr);
QString formatSmbChannelLabel(int ch, const QString &rawName);

ContinuityReport scanSmbRecordContinuity(
    const SmbReplayRecording &record,
    quint64 firstPoint,
    quint64 endPoint,
    quint32 channelMask,
    const ContinuityCheckOptions &options,
    const QVector<double> &probeFactors = {},
    const QVector<bool> &invertedFlags = {},
    const QVector<QString> &channelNames = {},
    const QVector<QString> &units = {},
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(int percent, quint64 donePoints, quint64 totalPoints)> &progressCb = {});

// 64 MiB 线程安全 LRU 轮次预取缓存（支持 ±8 轮后台预取，切换轮次 0ms 命中）
class SmbRoundPrefetchCache
{
public:
    explicit SmbRoundPrefetchCache(quint64 maxBytes = 64ULL * 1024ULL * 1024ULL);
    ~SmbRoundPrefetchCache();

    bool lookup(const QString &directory, quint32 round, quint32 channelMask,
                std::shared_ptr<const SmbReplayRecording> &outRec,
                SmbReplayWindow &outWin);
    bool contains(const QString &directory, quint32 round, quint32 channelMask) const;
    void insert(const QString &directory, quint32 round, quint32 channelMask,
                const std::shared_ptr<const SmbReplayRecording> &rec,
                const SmbReplayWindow &win);
    void invalidateDirectory(const QString &directory);
    void clear();
    quint64 totalBytes() const;
    int entryCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

#endif
