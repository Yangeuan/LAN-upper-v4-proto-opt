#ifndef WAVEFORMMODEL_H
#define WAVEFORMMODEL_H

#include <QObject>
#include <QVector>
#include <QColor>
#include <QString>
#include <QList>
#include <array>
#include <deque>
#include <memory>
#include <vector>
#include "ringbuffer.h"
#include "dataparser.h"
#include "frame_def.h"   // 新协议，提供 WD6522_CHANNEL_COUNT = 32
#include "scope_dsp.h"

// 触发模式 / 边沿 / 状态
enum class TrigMode  { Software = 0, Channel = 1, PulseWidth = 2 };
enum class TrigEdge  { Rising = 0, Falling = 1, Both = 2 };
enum class TrigState { Idle = 0, Wait = 1, Triggered = 2, Stopped = 3, Replay = 4 };

struct CapturePreviewPeak {
    int minimumPoint;
    int maximumPoint;
    qint16 minimum;
    qint16 maximum;
};

struct CapturePreview {
    static constexpr int blockPoints = 64;
    static constexpr int l2GroupSize = 64;
    quint32 mask = 0;
    quint32 hwAcMask = 0;
    int points = 0;
    int received = 0;
    quint32 sampleRate = 0;
    qint64 triggerPoint = 0;
    double triggerPointExact = 0.0;
    quint8 triggerEvent = 0;
    WaveFileTrigger trigger{};
    uint8_t cardRange = 0;
    ch_cfg_t channels{};
    std::array<QVector<CapturePreviewPeak>, WD6522_CHANNEL_COUNT> peaks;
    std::array<QVector<CapturePreviewPeak>, WD6522_CHANNEL_COUNT> peaksL2;
    std::array<double, WD6522_CHANNEL_COUNT> meanCode{};
    std::array<bool, WD6522_CHANNEL_COUNT> hasMeanCode{};

    static void buildL2Peaks(const QVector<CapturePreviewPeak> &l1, QVector<CapturePreviewPeak> &l2)
    {
        l2.clear();
        const int n = l1.size();
        if (n <= 0) return;
        l2.reserve((n + l2GroupSize - 1) / l2GroupSize);
        for (int i = 0; i < n; i += l2GroupSize) {
            const int end = qMin(i + l2GroupSize, n);
            CapturePreviewPeak p = l1.at(i);
            for (int k = i + 1; k < end; ++k) {
                const auto &o = l1.at(k);
                if (o.minimum < p.minimum) { p.minimum = o.minimum; p.minimumPoint = o.minimumPoint; }
                if (o.maximum > p.maximum) { p.maximum = o.maximum; p.maximumPoint = o.maximumPoint; }
            }
            l2.append(p);
        }
    }
};

struct RefWaveform {
    bool valid = false;
    bool visible = false;
    QString label;
    QString unit = QStringLiteral("V");
    double sampleRate = 0.0;
    double triggerPointExact = 0.0;
    double scalePerDiv = 1.0;
    double offsetVal = 0.0;
    QColor color = QColor(0xD6, 0xDC, 0xE5);
    QVector<double> values;
};

struct ChannelData {
    std::unique_ptr<SpscRingI16> ring;
    QVector<qint16> samples;            // 保留用于回放/历史
    QVector<double> processedSamples;   // 经过耦合/探头/滤波/平均后的物理值缓存
    QVector<double> envelopeMin;        // 包络模式最小值
    QVector<double> envelopeMax;        // 包络模式最大值
    std::deque<QVector<float>> avgHistory; // 平均模式滑窗历史
    QVector<double> avgSum;             // 平均模式 O(N) 增量累加和
    int avgEpoch = 0;
    int envEpoch = 0;
    int    triggerOffset = -1;
    double sampleRate    = 500000.0;
    double rangeVpp      = 5.0;
    double configuredRangeV = 5.0;
    double probe         = 1.0;         // 探头/传感器换算倍率（实时与回放均适用）
    uint8_t cardRange    = 0;
    double offsetV       = 0.0;         // ADC零偏校准
    double displayVoltPerDiv = 1.0;     // V3 每通道独立显示垂直档位
    double displayOffsetV    = 0.0;     // V3 每通道独立基线偏移（正值上移）
    QString alias;                      // 通道自定义名称
    QString unit         = QStringLiteral("V");
    CouplingMode coupling = CouplingMode::DC;
    bool   imp50Ohm      = false;
    bool   inverted      = false;
    int    bwLimitHz     = 0;
    bool   hwAcCoupled   = false;       // 连续流下硬件是否已施加 AC
    bool   enabled       = false;       // 左侧树勾选：允许采集
    bool   visible       = false;       // 右侧勾选：允许绘图
    bool   offlineData   = false;
    bool   isMinMax      = false;
    quint64 displayedSequence = 0;
    QColor color         = Qt::yellow;

    QString displayName(int ch) const {
        const QString base = QStringLiteral("CH%1").arg(ch);
        return alias.trimmed().isEmpty() ? base : QStringLiteral("%1 · %2").arg(base, alias.trimmed());
    }

    ChannelConditionParams conditionParams(bool hardwareAcApplied, double overrideRate = 0.0) const {
        ChannelConditionParams p;
        p.rangeVpp = rangeVpp;
        p.probe = probe;
        p.cardRange = cardRange;
        p.coupling = coupling;
        p.inverted = inverted;
        p.bwLimitHz = bwLimitHz;
        p.sampleRate = overrideRate > 0.0 ? overrideRate : sampleRate;
        p.offsetV = offsetV;
        p.hardwareAcApplied = hardwareAcApplied;
        return p;
    }

    explicit ChannelData(bool allocateRing = true)
        : ring(allocateRing ? std::make_unique<SpscRingI16>(1 << 20) : nullptr) {}
    ChannelData(const ChannelData&) = delete;
    ChannelData& operator=(const ChannelData&) = delete;
};

class WaveformModel : public QObject
{
    Q_OBJECT
public:
    static constexpr int kMathChannelIndex = WD6522_CHANNEL_COUNT;
    static constexpr int kRefCount = 2;

    explicit WaveformModel(QObject *parent = nullptr, int numChannels = WD6522_CHANNEL_COUNT,
                           bool allocateRings = true);

    using ChannelInfo = ChannelData;

    // ---- 基础接口 ----
    void clearAllBuffers();
    void setCaptureEndMs(double ms) { m_captureEndMs = ms; ++m_dataVersion; }
    double captureEndMs() const { return m_captureEndMs; }
    quint64 dataVersion() const { return m_dataVersion; }
    const CapturePreview &capturePreview() const { return m_capturePreview; }
    const CapturePreview &completedCapture() const { return m_completedCapture; }
    void showCaptureProgress(quint32 mask, int received, int points, quint32 rate,
                             const ch_cfg_t &channels, uint8_t cardRange, const WaveFileTrigger &trigger,
                             quint32 hwAcMask = 0);
    void commitCompletedCapture(quint32 mask, int points, quint32 rate,
                                const ch_cfg_t &channels, uint8_t cardRange,
                                const WaveFileTrigger &trigger, quint8 triggerEvent,
                                double exactTriggerPoint, quint32 hwAcMask = 0);
    void completeCapturePreview(quint8 triggerEvent);
    void clearCapturePreview();
    int  numChannels() const { return static_cast<int>(m_channels.size()); }
    const ChannelData &channelInfo(int ch) const { return *m_channels[ch]; }
    const ChannelData &channel(int ch) const     { return *m_channels[ch]; }
    ChannelData &channelWritable(int ch)         { return *m_channels[ch]; }
    // capacity == 0 表示保留已有环形缓存容量（仅在尚未分配时按默认 1M 点创建），
    // 防止 TCP 波形入队调用 ensureChannelRing(ch) 时把 >1M 定长采集预分配的大缓存缩回 1M。
    SpscRingI16 *ensureChannelRing(int ch, size_t capacity = 0);
    bool ringsAllowed() const { return m_ringsAllowed; }

    // ---- 数据到达通知 ----
    void notifyDataArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints);

    // ---- 触发参数 ----
    void setTrigLevel(double voltage);
    double trigLevel() const { return m_trigLevel; }
    void setTrigHorizontalPos(double posDiv);
    double trigHorizontalPos() const { return m_trigHorizontalPos; }
    void setTrigMode(TrigMode m);
    TrigMode trigMode() const { return m_trigMode; }
    void setTrigSource(int ch) { if (ch != m_trigSource) { m_trigSource = ch; emit trigSourceChanged(ch); } }
    int  trigSource() const { return m_trigSource; }
    void setTrigEdge(TrigEdge e) { if (e != m_trigEdge) { m_trigEdge = e; emit trigEdgeChanged(e); } }
    TrigEdge trigEdge() const { return m_trigEdge; }
    void setPulseWidthRangeUs(double minUs, double maxUs);
    double pulseMinUs() const { return m_pulseMinUs; }
    double pulseMaxUs() const { return m_pulseMaxUs; }
    void setTrigHoldoffMs(double ms);
    double trigHoldoffMs() const { return m_trigHoldoffMs; }
    void setRunning(bool running);
    bool isRunning() const { return m_running; }
    void rearmTrigger();
    void setExternalState(const QString &text) { m_extState = text; emit trigStateChanged(m_extState); }
    QString trigStateText() const;
    TrigState trigState() const { return m_trigState; }

    // ---- 通道配置 ----
    static QColor defaultColor(int ch);
    void setChannelColor(int ch, const QColor &c);
    void setChannelEnabled(int ch, bool en);
    void setChannelVisible(int ch, bool vis);
    void setChannelAlias(int ch, const QString &alias);
    void setChannelCoupling(int ch, CouplingMode c);
    bool isChannelImp50Ohm(int ch) const;
    void setChannelImp50Ohm(int ch, bool imp50);
    void setChannelProbe(int ch, double probe, const QString &unit);
    void setChannelInverted(int ch, bool inverted);
    void setChannelBwLimitHz(int ch, int bwHz);
    void setChannelDisplayScale(int ch, double vPerDiv);
    void setChannelDisplayOffset(int ch, double offsetVal);
    void notifyChannelAppearanceChanged(int ch);

    // ---- 采集处理 / Math / FFT / REF ----
    void setAcqProcessMode(AcqProcessMode mode);
    AcqProcessMode acqProcessMode() const { return m_acqProcessMode; }
    void setAverageCount(int count);
    int averageCount() const { return m_averageCount; }
    void resetAccumulation(int ch = -1);
    void rebuildCaptureProcessed(bool newFrame = false);
    QVector<double> recentPhysicalSamples(int ch, int maxPoints = 65536, double *outRate = nullptr,
                                          bool contiguousOnly = false) const;
    bool getProcessedSeries(int ch, QVector<double> &out, bool *outHasEnvelope = nullptr) const;

    void setMathConfig(const MathConfig &cfg);
    const MathConfig &mathConfig() const { return m_mathConfig; }
    QVector<double> computeMathSeries(double *outRate = nullptr, QString *outUnit = nullptr) const;

    void setFftConfig(const FftConfig &cfg);
    const FftConfig &fftConfig() const { return m_fftConfig; }

    bool captureRefWaveform(int slot, int sourceCh);
    void setRefVisible(int slot, bool visible);
    void clearRefWaveform(int slot);
    const RefWaveform &refWaveform(int slot) const;

    void setTimeScaleMs(double ms) { if (ms > 0.0) m_timeScaleMs = ms; }
    double timeScaleMs() const { return m_timeScaleMs; }
    int samplesPerScreen(int ch) const;
    bool isArmed() const { return m_armed; }

    bool isChannelEnabled(int ch) const;
    quint64 totalPushed() const { return m_totalPushed; }

    // ---- 测量功能（兼容保留 + 扩展）----
    bool statsVoltage(int ch, double *vMin, double *vMax, double *vAvg) const;
    double measureVpp(int ch) const;
    double measureVrms(int ch) const;
    static double rmsVoltage(const QVector<qint16> &samples, double scale, double offset);
    double measureFrequency(int ch) const;
    static double estimateFrequencyHz(const QVector<qint16> &samples, double sampleRate);
    double measurePeriod(int ch) const;
    double measurePositivePulseWidth(int ch) const;
    double measureNegativePulseWidth(int ch) const;
    double measureDutyCycle(int ch) const;
    QList<int> visibleChannels() const;
    QList<int> enabledChannels() const;
    quint32 enabledChannelMask() const;

    struct MeasureRow {
        double vpp = 0.0;
        double vmax = 0.0;
        double vmin = 0.0;
        double vavg = 0.0;
        double vrms = 0.0;
        double frequency = 0.0;
        double period = 0.0;
        double posWidth = 0.0;
        double negWidth = 0.0;
        double duty = 0.0;
    };
    MeasureRow computeMeasurements(int ch) const;

signals:
    void capturePreviewChanged();
    void dataChanged();
    void buffersCleared();
    void channelConfigChanged(int ch);
    void channelDisplayChanged(int ch);
    void trigStateChanged(const QString &text);
    void trigLevelChanged(double v);
    void trigModeChanged(TrigMode m);
    void trigSourceChanged(int ch);
    void trigEdgeChanged(TrigEdge e);
    void trigHorizontalPosChanged(double posDiv);
    void processingChanged();

private:
    void reprocessChannelCapture(int ch, bool newFrame);
    void clearChannelAccum(ChannelData &ch);

    double m_captureEndMs = 0.0;
    CapturePreview m_capturePreview;
    CapturePreview m_completedCapture;
    void publishState(TrigState st);

    std::vector<std::unique_ptr<ChannelData>> m_channels;
    bool m_ringsAllowed = true;
    double m_timeScaleMs = 0.05;
    double m_trigLevel = 0.0;
    double m_trigHorizontalPos = 0.0;
    TrigMode m_trigMode = TrigMode::Software;
    TrigEdge m_trigEdge = TrigEdge::Rising;
    int m_trigSource = 0;
    double m_pulseMinUs = 1.0;
    double m_pulseMaxUs = 100.0;
    double m_trigHoldoffMs = 0.0;
    bool m_running = false;
    bool m_armed = true;
    TrigState m_trigState = TrigState::Idle;
    QString m_extState;
    quint64 m_totalPushed = 0;
    quint64 m_nextAutoAt = 0;
    bool m_havePrevSrc = false;
    qint16 m_prevSrc = 0;

    AcqProcessMode m_acqProcessMode = AcqProcessMode::Sample;
    int m_averageCount = 16;
    MathConfig m_mathConfig;
    FftConfig m_fftConfig;
    std::array<RefWaveform, kRefCount> m_refs;
    quint64 m_dataVersion = 0;
};

#endif // WAVEFORMMODEL_H
