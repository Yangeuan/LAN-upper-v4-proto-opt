#ifndef PROTOCOL_ERROR_MONITOR_H
#define PROTOCOL_ERROR_MONITOR_H

#include "bus_protocol_decoders.h"
#include "serial_decoder.h"
#include "spi_decoder.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVector>
#include <array>
#include <atomic>
#include <vector>

class SpscRingI16;
class WaveformModel;

struct ProtocolErrorMonitorConfig {
    QString saveRootDir;
    double preTriggerMs = 10.0;        // 异常前保留波形时长 (ms)
    double postTriggerMs = 20.0;       // 异常后继续采集时长 (ms)
    double cooldownMs = 500.0;         // 两次触发抓捕最小冷却间隔 (ms)
    int maxSavedEvents = 200;          // 单次监控会话最多保存段数
    int maxDiskQuotaMB = 2048;         // 单次监控会话最大占盘配额 (MB)

    // 串口异常触发条件
    bool catchParityErr = true;
    bool catchFramingErr = true;
    bool catchBreak = true;

    // SPI 异常触发条件
    bool catchIncompleteWord = true;
    bool catchClkGlitch = true;

    // I²C / CAN / ARINC 429 / MIL-STD-1553B 协议异常触发条件
    bool catchGenericBusErr = true;

    // 命中即停（软触发）：实时示波运行中命中异常或特征帧时自动停止采集并定格波形
    bool stopAcquisitionOnHit = false;

    // 可选特征值匹配（空格分隔十六进制序列，如 "EE" 或 "AA 55" 或 CAN ID "123"）
    QString matchHexPattern;

    // true: 保存全部已使能通道 + 协议通道；false: 仅保存协议涉及通道（极省空间）
    bool saveAllEnabledChannels = true;

    static QString defaultSaveRootDir();
};
Q_DECLARE_METATYPE(ProtocolErrorMonitorConfig)

struct ProtocolErrorEvent {
    int eventIndex = 0;                // 会话内 1-based 序号
    quint64 recordId = 0;              // v2 标准记录 ID（与子目录名一致）
    QDateTime wallTime;                // 捕获本地时间
    ProtocolBusKind busKind = ProtocolBusKind::Serial;
    QString errorType;                 // 例如：校验错误 / 帧格式错 / 总线中断 / SPI残缺字 / 特征匹配
    QString summary;                   // 简短详情
    double sampleRate = 0.0;
    quint32 savedChannelMask = 0;
    quint64 savedPoints = 0;
    quint64 errorOffsetSample = 0;     // 异常样点相对片段起点的偏移（写入 record.json trigger.point，回放 T=0 对齐）
    QString recordDir;                 // 完整 v2 记录目录路径，可直接交给 RecordReplayPanel::openRoot()
    quint64 diskBytes = 0;
};
Q_DECLARE_METATYPE(ProtocolErrorEvent)

struct ProtocolErrorMonitorStats {
    bool running = false;
    qint64 elapsedMs = 0;
    quint64 scannedSamples = 0;
    quint64 decodedItems = 0;
    quint64 detectedErrors = 0;
    int savedEvents = 0;
    int inFlightSaves = 0;
    quint64 totalSavedBytes = 0;
    bool quotaReached = false;
    QString statusText;
};
Q_DECLARE_METATYPE(ProtocolErrorMonitorStats)

// ============================================================================
// 示波模式 7x24h 协议异常连续监控抓捕引擎
//   - 正常流量零落盘、O(1) 恒定内存（复用流式 SIMD int16 串口/SPI 状态机）
//   - 命中异常/特征后按 [preMs, postMs] 从环形缓冲或单帧采集无损截取，后台异步保存为
//     标准 v2 记录（含 record.json + seg.bin + seg.ovw + record.end + decoded_snippet.csv + error_event.json）
//   - 保存片段可直接一键跳转回放页打开，T=0 自动锚定异常时刻
// ============================================================================
class ProtocolErrorMonitor : public QObject
{
    Q_OBJECT
public:
    explicit ProtocolErrorMonitor(QObject *parent = nullptr);
    ~ProtocolErrorMonitor() override;

    bool start(WaveformModel *model,
               ProtocolBusKind busKind,
               const SerialDecoderConfig &serCfg,
               const SpiDecoderConfig &spiCfg,
               const ProtocolErrorMonitorConfig &monCfg,
               QString *errOut = nullptr,
               const GenericBusFullConfig &busCfg = GenericBusFullConfig{});
    void stop();
    bool isRunning() const { return m_running; }

    void updateProtocolConfig(ProtocolBusKind busKind,
                              const SerialDecoderConfig &serCfg,
                              const SpiDecoderConfig &spiCfg,
                              const GenericBusFullConfig &busCfg = GenericBusFullConfig{});

    const QVector<ProtocolErrorEvent> &events() const { return m_events; }
    void clearEvents();
    ProtocolErrorMonitorStats currentStats() const;

    // 导出本次监控事件汇总表为 CSV
    bool exportSessionLogCsv(const QString &filePath, QString *errOut = nullptr) const;

    // 无下位机联调自测：向实时示波模型注入一段含真实协议错误的模拟波形，端到端触发监控与落盘
    bool injectSimulatedError(WaveformModel *model, QString *errOut = nullptr);

    // 阻塞等待后台异步写盘任务完成（主要用于自动化测试或有序退出）
    bool waitForPendingSaves(int timeoutMs = 5000) const;

signals:
    void runningChanged(bool running);
    void eventCaptured(const ProtocolErrorEvent &event);
    void statsUpdated(const ProtocolErrorMonitorStats &stats);
    void monitorError(const QString &message);
    void softTriggerStopRequested(ProtocolBusKind busKind, const QString &errorType, const QString &summary);

private:
    struct PendingCapture {
        bool active = false;
        bool indexedSource = false;
        quint64 errorGlobalSample = 0;
        quint64 preStartSample = 0;
        quint64 targetEndSample = 0;
        qint64 createdElapsedMs = 0;
        QDateTime wallTime;
        QString errorType;
        QString summary;
    };

    struct ChannelSaveSnapshot {
        int ch = 0;
        uint8_t rangeCode = 5;
        uint8_t cardRange = 0;
        double scaleVPerLsb = 5.0 / 32768.0;
        double offsetV = 0.0;
        QString coupling;
        quint32 impedanceOhm = 1000000u;
        QString name;
        QVector<qint16> samples;
    };

    struct SaveJob {
        int eventIndex = 0;
        quint64 recordId = 0;
        QString saveRootDir;
        QString recordDir;
        QDateTime wallTimeUtc;
        ProtocolBusKind busKind = ProtocolBusKind::Serial;
        SerialDecoderConfig serCfg;
        SpiDecoderConfig spiCfg;
        GenericBusFullConfig busCfg;
        ProtocolErrorMonitorConfig monCfg;
        double sampleRate = 1000000.0;
        quint64 errorOffsetSample = 0;
        QString errorType;
        QString summary;
        QVector<ChannelSaveSnapshot> channels;
    };

    void onModelDataChanged();
    void onModelBuffersCleared();
    void onWatchdogTick();

    int primaryMonitorChannel() const;
    void resetStreamDecoders(double sampleRate);
    void parseMatchPattern();
    void handleSerialFrames(int busId, const CompactSerialFrame *frames, size_t count);
    void handleSpiWords(const CompactSpiWord *words, size_t count);
    void decodeGenericBusWindow(bool flushTail);
    bool matchGenericBusFramePattern(const BusDecodedFrame &f) const;
    void evaluateTrigger(quint64 errorGlobalSample, const QString &errorType, const QString &summary,
                         bool fromFiniteCapture);

    bool scanRingDelta();
    bool scanCompletedCapture();
    void tryFinalizePendingRingCapture(quint64 currentEndSample, bool forceTimeout);
    void dispatchFiniteCaptureSave(quint64 errorSample, const QString &errorType, const QString &summary);
    void dispatchSaveJob(SaveJob &&job);
    QVector<int> collectSaveChannels() const;
    quint64 allocateRecordId(const QDateTime &utcNow);
    void emitStatsNow();

    static bool readRingSlice(const SpscRingI16 *ring,
                              bool indexed,
                              quint64 startSample,
                              quint64 count,
                              qint16 *dst);
    static bool executeSaveJob(const SaveJob &job, ProtocolErrorEvent &outEvent, QString *errOut);

    QPointer<WaveformModel> m_model;
    QMetaObject::Connection m_connData;
    QMetaObject::Connection m_connCleared;
    QTimer m_watchdogTimer;
    QElapsedTimer m_sessionTimer;

    bool m_running = false;
    ProtocolBusKind m_busKind = ProtocolBusKind::Serial;
    SerialDecoderConfig m_serCfg;
    SpiDecoderConfig m_spiCfg;
    GenericBusFullConfig m_busCfg;
    ProtocolErrorMonitorConfig m_monCfg;

    QVector<quint32> m_matchPattern;
    std::array<int, 2> m_serMatchPos{{0, 0}};
    int m_spiMosiMatchPos = 0;
    int m_spiMisoMatchPos = 0;

    SerialBusStreamDecoder m_serTxDec;
    SerialBusStreamDecoder m_serRxDec;
    SpiBusStreamDecoder m_spiDec;

    // 通用四总线（I²C / CAN / ARINC 429 / 1553B）O(1) 滑窗流式状态
    QVector<double> m_busWinA;
    QVector<double> m_busWinB;
    quint64 m_busWinStartGlobal = 0;
    quint64 m_busCommittedStart = 0;

    double m_streamSampleRate = 0.0;
    bool m_hasCursor = false;
    bool m_indexedMode = false;
    quint64 m_lastScannedGlobal = 0;
    quint64 m_lastCompletedVersion = 0;

    bool m_hasLastTrigger = false;
    quint64 m_lastTriggerSample = 0;
    qint64 m_lastTriggerElapsedMs = -1;
    PendingCapture m_pending;

    // 复用扫描暂存区（避免高频热路径堆分配）
    std::array<std::vector<qint16>, 4> m_scanBufs;

    // 统计与会话记录
    quint64 m_scannedSamples = 0;
    quint64 m_decodedItems = 0;
    quint64 m_detectedErrors = 0;
    int m_nextEventIndex = 1;
    quint64 m_lastAllocatedRecordId = 0;
    quint64 m_totalSavedBytes = 0;
    bool m_quotaReached = false;
    std::shared_ptr<std::atomic<int>> m_inFlightSaves;
    QVector<ProtocolErrorEvent> m_events;
    qint64 m_lastStatsEmitMs = -1000;
};

#endif // PROTOCOL_ERROR_MONITOR_H
