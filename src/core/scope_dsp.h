#ifndef SCOPE_DSP_H
#define SCOPE_DSP_H

#include <QColor>
#include <QHash>
#include <QMetaType>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QVector>
#include <array>
#include <vector>

enum class CouplingMode : uint8_t { DC = 0, AC = 1, GND = 2 };

enum class AcqProcessMode : int {
    Sample = 0,
    PeakDetect = 1,
    Average = 2,
    HiRes = 3,
    Envelope = 4
};

enum class TraceRenderMode : int {
    Linear = 0,
    Sinc = 1,
    Dots = 2
};

enum class MathOp : int {
    Sub = 0,
    Add = 1,
    Mul = 2,
    Diff = 3,
    Integ = 4,
    LowPass = 5
};

enum class FftWindow : int {
    Hann = 0,
    Hamming = 1,
    Blackman = 2,
    FlatTop = 3,
    Rectangular = 4
};

enum class MeasureMetric : int {
    Vpp = 0,
    Rms,
    Mean,
    Min,
    Max,
    Freq,
    Period,
    AcRms,
    PosWidth,
    NegWidth,
    Duty,
    RiseTime,
    FallTime,
    Overshoot,
    Count
};

struct ChannelConditionParams {
    double rangeVpp = 5.0;
    double probe = 1.0;
    uint8_t cardRange = 0;
    CouplingMode coupling = CouplingMode::DC;
    bool inverted = false;
    int bwLimitHz = 0;
    double sampleRate = 1000000.0;
    double offsetV = 0.0;
    bool hardwareAcApplied = false;
};

struct MathConfig {
    bool enabled = false;
    MathOp op = MathOp::Sub;
    int srcA = 0;
    int srcB = 1;
    double scalePerDiv = 1.0;
    double offsetVal = 0.0;
    double lowPassHz = 10000.0;
    QColor color = QColor(0xFF, 0x9F, 0x43);
};

struct FftConfig {
    enum { AutoSampleLimit = 16384, MaxSamplePoints = 65536 };

    bool enabled = false;
    int sourceCh = 0;
    FftWindow window = FftWindow::Hann;
    bool unitDbv = true;
    int samplePoints = 0; // 0: automatic length
    double startHz = 0.0;
    double stopHz = 0.0; // 0: Nyquist

    static bool supportsSamplePoints(int points)
    {
        return points == 0 || (points >= 1024 && points <= MaxSamplePoints &&
                               (points & (points - 1)) == 0);
    }
};

struct FftPeak {
    double freqHz = 0.0;
    double magnitude = 0.0;
};

struct FftResult {
    bool valid = false;
    bool unitDbv = true;
    int fftSize = 0;
    int inputPoints = 0;
    double sampleRate = 0.0;
    double freqStepHz = 0.0;
    double nyquistHz = 0.0;
    double yMin = -120.0;
    double yMax = 20.0;
    QString unitLabel;
    QVector<double> frequenciesHz;
    QVector<double> magnitudes;
    QVector<FftPeak> peaks;
};

struct ScopeMeasureResult {
    bool valid = false;
    quint64 points = 0;
    double minV = 0.0;
    double maxV = 0.0;
    double meanV = 0.0;
    double vpp = 0.0;
    double rmsV = 0.0;
    double acRmsV = 0.0;
    double vBase = 0.0;
    double vTop = 0.0;
    double freqHz = 0.0;
    double periodSec = 0.0;
    double posWidthSec = 0.0;
    double negWidthSec = 0.0;
    double dutyPct = 0.0;
    double riseTimeSec = 0.0;
    double fallTimeSec = 0.0;
    double overshootPct = 0.0;

    double metricValue(MeasureMetric metric, bool *hasValue = nullptr) const;
};

struct DualMeasureResult {
    bool valid = false;
    double freqHz = 0.0;
    double delaySec = 0.0;
    double phaseDeg = 0.0;
};

struct AutosetAnalysis {
    bool valid = false;
    bool hasPeriodic = false;
    bool clipped = false;
    double minV = 0.0;
    double maxV = 0.0;
    double meanV = 0.0;
    double midV = 0.0;
    double vpp = 0.0;
    double acRmsV = 0.0;
    double vBase = 0.0;
    double vTop = 0.0;
    double trigLevelV = 0.0;
    double freqHz = 0.0;
    double spanMs = 0.0;
    double snrLinear = 0.0;
    double qualityScore = 0.0;
};

struct MetricStats {
    quint64 count = 0;
    double current = 0.0;
    double mean = 0.0;
    double m2 = 0.0;
    double minimum = 0.0;
    double maximum = 0.0;

    void push(double value);
    void clear();
    double stdDev() const;
};

class MeasurementStatsAccumulator
{
public:
    void reset();
    void resetChannel(int ch);
    void record(int ch, const ScopeMeasureResult &result);
    MetricStats stats(int ch, MeasureMetric metric) const;

private:
    static constexpr int kChannels = 33; // CH0..CH31 + M1
    static constexpr int kMetrics = static_cast<int>(MeasureMetric::Count);
    std::array<std::array<MetricStats, kMetrics>, kChannels> m_data{};
};

enum class ContinuityAnomalyKind : int {
    StepJump = 0,       // 相邻样点突变（幅值/相位跳变）
    SlopeBreak = 1,     // 二阶预测残差折点（过零反向斜率突变）
    FlatlineStuck = 2   // 异常连续死值/零填充卡死
};

enum class ContinuitySensitivity : int {
    Strict = 0,         // 严格（适合低噪正弦/精密模拟）
    Standard = 1,       // 标准（推荐，兼顾噪声与跳变检出）
    Relaxed = 2,        // 宽松（适合高噪/陡峭信号）
    Custom = 3          // 自定义幅值跳变阈值
};

struct ContinuityCheckOptions {
    ContinuitySensitivity sensitivity = ContinuitySensitivity::Standard;
    double customStepThresholdV = 0.5;   // sensitivity == Custom 时生效
    bool detectSlopeBreak = true;
    bool detectFlatline = true;
    int flatlineMinRun = 64;             // 连续完全相等的最少样点数
    int maxEventsPerChannel = 2000;      // 单通道记录明细上限（计数不截断）
    int calibrationMaxSamples = 262144;  // 自适应基线校准最多取样数
};

struct ContinuityEvent {
    int channel = 0;
    QString channelName;
    QString unit = QStringLiteral("V");
    ContinuityAnomalyKind kind = ContinuityAnomalyKind::StepJump;
    quint64 sampleIndex = 0;       // 全局样点索引
    double timeMs = 0.0;           // 相对参考时间 (ms)，用于波形定位
    qint64 utcEpochNs = -1;        // 若有绝对时标，对应 UTC ns，否则 -1
    double prevValue = 0.0;
    double currValue = 0.0;
    double stepDelta = 0.0;        // curr - prev
    double predictedResidual = 0.0;// x[i] - (2*x[i-1] - x[i-2])
    quint64 gapFromPrevPts = 0;    // 距同通道上一断点样点数（首个为 0）
    quint32 runLength = 1;         // FlatlineStuck 时为连续卡死长度
};

struct ContinuityChannelSummary {
    int channel = 0;
    QString channelName;
    QString unit = QStringLiteral("V");
    quint64 totalSamples = 0;
    double minV = 0.0;
    double maxV = 0.0;
    double vpp = 0.0;
    double baselineStepP99 = 0.0;
    double baselineResidualP99 = 0.0;
    double stepThresholdV = 0.0;
    double slopeThresholdV = 0.0;
    double maxAbsStepV = 0.0;
    double maxAbsResidualV = 0.0;
    quint64 stepJumpCount = 0;
    quint64 slopeBreakCount = 0;
    quint64 flatlineCount = 0;
    quint64 dominantSpacingPts = 0;    // 最常见的断点周期样点数（如 2048）
    quint64 dominantSpacingCount = 0;
    quint64 totalSpacings = 0;
    bool eventsTruncated = false;

    quint64 totalAnomalies() const { return stepJumpCount + slopeBreakCount + flatlineCount; }
    bool hasPeriodicSpacing() const
    {
        return dominantSpacingPts >= 4 && dominantSpacingCount >= 3 &&
               totalSpacings > 0 && dominantSpacingCount * 4 >= totalSpacings;
    }
};

struct ContinuityReport {
    QString sourceName;
    double nominalSampleRateHz = 0.0;
    double actualSampleRateHz = 0.0;
    bool rateShortfall = false;
    quint32 fifoOverflows = 0;
    quint32 ringStalls = 0;
    bool segmentGapDetected = false;
    bool isSmbRecord = false;
    bool hasAbsoluteTime = false;
    bool cancelled = false;
    quint64 rangeFirstPoint = 0;
    quint64 rangeEndPoint = 0;
    quint64 scannedPointsPerChannel = 0;
    QString error;
    QStringList warnings;
    QVector<ContinuityChannelSummary> channels;
    QVector<ContinuityEvent> events;

    quint64 totalAnomalies() const
    {
        quint64 sum = 0;
        for (const auto &ch : channels) sum += ch.totalAnomalies();
        return sum;
    }
    bool isHealthy() const
    {
        return error.isEmpty() && !cancelled && totalAnomalies() == 0 &&
               !rateShortfall && fifoOverflows == 0 && !segmentGapDetected;
    }
};

class ContinuityStreamAnalyzer
{
public:
    ContinuityStreamAnalyzer() = default;

    void configure(int channel, const QString &channelName, const QString &unit,
                   double sampleRateHz, double channelRangeV,
                   const ContinuityCheckOptions &options,
                   double timeBaseOffsetMs = 0.0,
                   qint64 baseUtcEpochNs = -1,
                   quint64 baseTimeSampleIndex = 0);

    // 阶段 1：送入校准样本以自适应估计正常 |d1| 与二阶残差 |e2| 的 P99 基线
    void feedCalibration(const double *samples, int count);
    void feedCalibrationInt16(const qint16 *samples, int count, double scale, double offset);
    void finalizeCalibration();

    // 阶段 2：流式逐块扫描（支持跨文件分段/块边界连续追踪；不连续块可先调用 resetContinuityBridge）
    void resetContinuityBridge();
    void feedScanChunk(const double *samples, int count, quint64 chunkFirstSampleIndex);
    void feedScanChunkInt16(const qint16 *samples, int count, quint64 chunkFirstSampleIndex,
                            double scale, double offset);
    void finalizeScan();

    const ContinuityChannelSummary &summary() const { return m_summary; }
    const QVector<ContinuityEvent> &events() const { return m_events; }

private:
    bool recordAnomaly(ContinuityAnomalyKind kind, quint64 sampleIndex,
                       double prevVal, double currVal, double stepDelta,
                       double residual, quint32 runLength);
    void flushFlatlineRun();
    double sampleIndexToTimeMs(quint64 idx) const;
    qint64 sampleIndexToUtcNs(quint64 idx) const;

    ContinuityCheckOptions m_opts;
    ContinuityChannelSummary m_summary;
    QVector<ContinuityEvent> m_events;
    double m_sampleRateHz = 0.0;
    double m_channelRangeV = 0.0;
    double m_timeBaseOffsetMs = 0.0;
    qint64 m_baseUtcEpochNs = -1;
    quint64 m_baseTimeSampleIndex = 0;

    // 校准状态
    bool m_calibrated = false;
    bool m_calHasPrev1 = false;
    bool m_calHasPrev2 = false;
    double m_calPrev1 = 0.0;
    double m_calPrev2 = 0.0;
    double m_calMin = 0.0;
    double m_calMax = 0.0;
    bool m_calHasMinMax = false;
    std::vector<double> m_calD1;
    std::vector<double> m_calE2;

    // 流式扫描状态
    bool m_hasPrev1 = false;
    bool m_hasPrev2 = false;
    double m_prev1 = 0.0;
    double m_prev2 = 0.0;
    bool m_hasIntBridge = false;
    qint32 m_prev1Raw = 0;
    qint32 m_prev2Raw = 0;
    qint16 m_flatValRaw = 0;
    bool m_hasMinMax = false;
    bool m_hasLastAnomaly = false;
    ContinuityAnomalyKind m_lastAnomalyKind = ContinuityAnomalyKind::StepJump;
    quint64 m_lastAnomalyIdx = 0;
    quint64 m_lastStepStartIdx = 0;
    double m_lastStepMaxAbsDelta = 0.0;
    bool m_lastStepHasStoredEvent = false;
    bool m_hasLastSpacedAnomaly = false;
    quint64 m_lastSpacedAnomalyIdx = 0;

    // 平直卡死状态
    double m_flatVal = 0.0;
    quint64 m_flatStartIdx = 0;
    quint32 m_flatRun = 0;

    // 断点间隔直方图
    QHash<quint64, quint64> m_spacingHist;
};

namespace ScopeDsp {

ContinuityChannelSummary analyzeContinuity(const QVector<double> &samples,
                                           double sampleRateHz,
                                           double channelRangeV,
                                           const ContinuityCheckOptions &options,
                                           int channel,
                                           const QString &channelName,
                                           const QString &unit,
                                           QVector<ContinuityEvent> *outEvents = nullptr,
                                           quint64 baseSampleIndex = 0,
                                           double timeBaseOffsetMs = 0.0,
                                           qint64 baseUtcEpochNs = -1);

QString continuityAnomalyKindName(ContinuityAnomalyKind kind);

double effectiveScale(const ChannelConditionParams &params);

void conditionSamplesInPlace(const qint16 *raw, int count,
                             const ChannelConditionParams &params,
                             QVector<double> &out);

QVector<double> conditionSamples(const qint16 *raw, int count,
                                 const ChannelConditionParams &params);

void applyLowPassInPlace(QVector<double> &values, double cutoffHz, double sampleRate);

QVector<double> applyHiRes(const QVector<double> &values, int boxWidth);

QVector<QPointF> interpolateSinc(const QVector<double> &values, int firstIndex, int lastIndex,
                                 int subSteps = 8, int radius = 8);

QVector<double> computeMath(const MathConfig &cfg,
                            const QVector<double> &a,
                            const QVector<double> &b,
                            double sampleRate,
                            const QString &unitA,
                            const QString &unitB,
                            QString *outUnit = nullptr);

FftResult computeFft(const QVector<double> &samples, double sampleRate,
                     FftWindow window, bool unitDbv, int samplePoints = 0);

constexpr quint32 kMeasureMetricAmpMask =
    (1u << int(MeasureMetric::Vpp)) | (1u << int(MeasureMetric::Rms)) |
    (1u << int(MeasureMetric::Mean)) | (1u << int(MeasureMetric::Min)) |
    (1u << int(MeasureMetric::Max)) | (1u << int(MeasureMetric::AcRms));
constexpr quint32 kMeasureMetricHistMask =
    (1u << int(MeasureMetric::Overshoot));
constexpr quint32 kMeasureMetricEdgeMask =
    (1u << int(MeasureMetric::Freq)) | (1u << int(MeasureMetric::Period)) |
    (1u << int(MeasureMetric::PosWidth)) | (1u << int(MeasureMetric::NegWidth)) |
    (1u << int(MeasureMetric::Duty)) | (1u << int(MeasureMetric::RiseTime)) |
    (1u << int(MeasureMetric::FallTime));
constexpr quint32 kMeasureMetricAllMask = ~0u;

ScopeMeasureResult measureChannel(const QVector<double> &samples, double sampleRate);
ScopeMeasureResult measureChannel(const QVector<double> &samples, double sampleRate, quint32 metricMask);
ScopeMeasureResult measureChannelRaw(const qint16 *raw, int count,
                                     const ChannelConditionParams &params,
                                     double sampleRate,
                                     quint32 metricMask = kMeasureMetricAllMask,
                                     bool hasGlobalMean = false,
                                     double globalMeanCode = 0.0);

DualMeasureResult measureDual(const QVector<double> &samplesA,
                              const QVector<double> &samplesB,
                              double sampleRate);

AutosetAnalysis analyzeForAutoset(const QVector<double> &samples,
                                  double sampleRate,
                                  double channelRangeVpp = 0.0);

double snapAutosetVerticalScale(double vpp, double targetDivs = 4.8);
double snapAutosetTimeScaleMs(double periodMs, double sampleRate, double targetCycles = 3.0);

bool measurePulseWidthAtIndex(const QVector<double> &samples, double sampleRate,
                              double centerIndex, double level,
                              bool positivePulse, double *outWidthUs);

double refineTriggerCrossing(const qint16 *raw, int count, int triggerPoint,
                             double pinScale, double offsetV, double levelPinV,
                             bool fallingPin, int halfWindow = 64,
                             bool *foundOut = nullptr);

QString metricName(MeasureMetric metric);
QString formatSiValue(double value, const QString &unit, int sigDigits = 4);
QString formatMetricValue(MeasureMetric metric, double value, bool hasValue,
                          const QString &unit = QStringLiteral("V"));

} // namespace ScopeDsp

Q_DECLARE_METATYPE(ContinuityReport)

#endif // SCOPE_DSP_H
