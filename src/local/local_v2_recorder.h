#ifndef LOCAL_V2_RECORDER_H
#define LOCAL_V2_RECORDER_H

#include "frame_def.h"

#include <QFile>
#include <QMutex>
#include <QString>
#include <QVector>
#include <QWaitCondition>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <thread>
#include <vector>

struct LocalRecordChannelMeta {
    uint8_t ch = 0;
    QString name;
    uint8_t rangeCode = 0;
    double rangeV = 10.0;
    double scaleVPerLsb = 12.0 / 32768.0;
    double offsetV = 0.0;
    QString coupling = QStringLiteral("DC");
    uint32_t impedanceOhm = 1000000u;
};

struct LocalRecordOpenConfig {
    QString rootDir;
    QString boardModel = QStringLiteral("WD6522");
    uint8_t acqMode = 1;         // 0 = 定长触发, 1 = 连续流
    bool triggerRun = false;     // 模式 3: 多轮重复触发
    uint32_t sampleRateHz = 100000u;
    uint32_t channelMask = 0u;
    uint8_t cardRange = 0u;
    uint64_t configuredPointsPerCh = 0u;
    std::vector<LocalRecordChannelMeta> channels;

    // 触发配置（定长模式有效）
    bool hasTrigger = false;
    uint8_t trigMode = 0;
    uint8_t trigChannel = 0;
    uint8_t trigEdge = 0;
    int32_t trigLevelUv = 0;
    uint64_t triggerPoint = 0;
};

struct LocalRecordStatsSnapshot {
    uint64_t recordId = 0;
    uint64_t writtenPoints = 0;
    uint64_t writtenBytes = 0;
    uint32_t completedSegments = 0;
    uint32_t completedRounds = 0;
    uint32_t queueDepth = 0;
    uint32_t queueCapacity = 0;
    uint32_t queueStalls = 0;
    bool writerError = false;
};

/**
 * @brief 跨平台（Windows / Linux）WD 存储格式 v2 异步无损录盘器。
 *
 * 严格遵循 docs/protocol/WD存储格式v2接入规范.md，写入 record.json(v2)、time_anchors.csv、
 * seg-NNNNNNNN.bin(64B WD22 头)、seg-NNNNNNNN.ovw(44B WDOV 缩略图)、trigger.event、
 * record.end(24B)，以及重复触发模式的 round-NNNNNNNN/ 与 rounds.done。
 * 连续流模式使用独立写盘线程 + 有界队列，避免磁盘刷新阻塞 PCIe DMA 采集。
 */
class LocalV2Recorder
{
public:
    LocalV2Recorder();
    ~LocalV2Recorder();

    static uint64_t allocateNextRecordId(const QString &rootDir);

    bool open(const LocalRecordOpenConfig &cfg, QString *errOut = nullptr);

    // 连续流或单次定长记录追加一块按启用通道紧凑平面排列的数据（chCount * pointsPerCh）
    bool pushBlock(std::vector<int16_t> &&planarSamples, uint32_t pointsPerCh,
                   int64_t endTaiEpochNs, int64_t monoNs);

    // 模式 3 重复触发：一次性写入并原子提交一个完整 round-NNNNNNNN 目录
    bool writeTriggerRound(const int16_t *planarSamples, uint32_t pointsPerCh,
                           uint8_t triggerEvent, int64_t triggerTaiEpochNs,
                           int64_t monoNs, uint32_t *outRoundIndex = nullptr,
                           QString *errOut = nullptr);

    bool finish(int32_t status, uint8_t singleTriggerEvent = 0);
    void abort();

    bool isOpen() const { return m_open.load(); }
    uint64_t recordId() const { return m_recordId; }
    QString recordDir() const { return m_recordDir; }
    LocalRecordStatsSnapshot stats() const;

private:
    struct QueuedBlock {
        std::vector<int16_t> planar;
        uint32_t points = 0;
        int64_t endTaiNs = 0;
        int64_t monoNs = 0;
    };

    void writerThreadLoop();
    bool writeBlockSync(const int16_t *planar, uint32_t points, int64_t endTaiNs, int64_t monoNs);
    bool openNewSegment(uint64_t firstPoint, int64_t firstTaiNs);
    bool closeCurrentSegment();
    bool writeOverviewFile(const QString &path, uint32_t segIdx, uint64_t firstPoint,
                           uint32_t pointCount, const std::vector<std::vector<int16_t>> &ovwPairs) const;
    bool writeRecordJson(double actualRateHz, bool hasActualRate) const;
    void appendTimeAnchor(uint64_t sampleIndex, int64_t taiNs, int64_t monoNs);
    static bool writeEndFile(const QString &path, uint64_t recordId, int32_t status,
                             uint32_t count, uint64_t totalPoints);
    static bool writeTriggerEventFile(const QString &path, uint8_t event);
    static bool writeRoundsDoneFile(const QString &dirPath, uint32_t completedRounds);
    static QString taiToUtcIso(int64_t taiEpochNs);
    static int64_t currentTaiEpochNs();

    static constexpr int64_t kTaiMinusUtcSec = 37;
    static constexpr uint32_t kOvwBucketPoints = 256u;
    static constexpr uint64_t kMaxSegmentBytes = 64ULL * 1024ULL * 1024ULL;
    static constexpr size_t kMaxQueuedBlocks = 64;

    LocalRecordOpenConfig m_cfg{};
    uint32_t m_chCount = 0;
    uint64_t m_recordId = 0;
    QString m_recordDir;
    int64_t m_startTaiNs = 0;
    int64_t m_startMonoNs = 0;
    int64_t m_firstAnchorTaiNs = -1;
    uint64_t m_firstAnchorSample = 0;
    int64_t m_lastAnchorTaiNs = -1;
    uint64_t m_lastAnchorSample = 0;

    // 当前活动分段状态（仅在写线程或无写线程时访问）
    QFile m_segFile;
    QString m_segPath;
    uint32_t m_segIndex = 0;
    uint64_t m_segFirstPoint = 0;
    uint32_t m_segPoints = 0;
    uint64_t m_segBytes = 0;
    int64_t m_segFirstTaiNs = 0;
    int64_t m_segLastTaiNs = 0;
    std::vector<std::vector<int16_t>> m_segOvw;
    std::vector<int16_t> m_bucketMin;
    std::vector<int16_t> m_bucketMax;
    uint32_t m_bucketFill = 0;

    QFile m_anchorFile;

    std::atomic<bool> m_open{false};
    std::atomic<bool> m_writerError{false};
    std::atomic<uint64_t> m_writtenPoints{0};
    std::atomic<uint64_t> m_writtenBytes{0};
    std::atomic<uint32_t> m_completedSegments{0};
    std::atomic<uint32_t> m_completedRounds{0};
    std::atomic<uint32_t> m_queueStalls{0};

    // 异步写盘队列（连续流模式启用）
    bool m_asyncEnabled = false;
    mutable QMutex m_queueMutex;
    QWaitCondition m_queueCond;
    std::deque<QueuedBlock> m_queue;
    bool m_stopRequested = false;
    std::thread m_writerThread;
};

#endif // LOCAL_V2_RECORDER_H
