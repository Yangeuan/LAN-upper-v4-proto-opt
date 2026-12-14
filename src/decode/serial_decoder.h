#ifndef SERIAL_DECODER_H
#define SERIAL_DECODER_H

#include "protocol_decode_store.h"
#include "scope_dsp.h"
#include "smb_record_reader.h"

#include <QMetaType>
#include <QString>
#include <QVector>
#include <atomic>
#include <functional>

enum class SerialProtocol : int {
    UartTtl = 0,
    Rs232   = 1,
    Rs485   = 2,
    Rs422   = 3
};

enum class SerialParity : int {
    None  = 0,
    Even  = 1,
    Odd   = 2,
    Mark  = 3,
    Space = 4
};

enum class SerialBitOrder : int {
    LsbFirst = 0,
    MsbFirst = 1
};

enum class SerialDisplayRadix : int {
    Hex   = 0,
    Ascii = 1,
    Dec   = 2,
    Bin   = 3
};

struct SerialDecoderConfig {
    bool enabled = false;
    SerialProtocol protocol = SerialProtocol::UartTtl;
    bool differential = false;
    int chA = 0;
    int chB = 1;
    bool enableRx = true;
    int rxChA = 2;
    int rxChB = 3;
    int baudRate = 115200;
    int dataBits = 8;
    SerialParity parity = SerialParity::None;
    double stopBits = 1.0;
    SerialBitOrder bitOrder = SerialBitOrder::LsbFirst;
    double thresholdV = 1.65;
    double hysteresisV = 0.20;
    bool invertLogic = false;
    double packetGapChars = 3.5;
    bool decodeModbusRtu = false;
    SerialDisplayRadix radix = SerialDisplayRadix::Hex;
    bool showBusOverlay = true;
    bool showDiffTrace = true;
    bool showThresholdLine = false;

    void applyProtocolPreset(SerialProtocol proto);
    bool hasRxBus() const { return protocol == SerialProtocol::Rs422 && enableRx; }
    quint32 requiredChannelMask() const;
};
Q_DECLARE_METATYPE(SerialDecoderConfig)

struct SerialDecodedFrame {
    int busId = 0;            // 0 = 主总线 / TX, 1 = RX (RS-422)
    quint64 startSample = 0;
    quint64 endSample = 0;
    double startTimeMs = 0.0;
    double endTimeMs = 0.0;
    quint16 value = 0;
    bool parityError = false;
    bool framingError = false;
    bool isBreak = false;

    bool hasError() const { return parityError || framingError || isBreak; }
    QString busLabel(SerialProtocol proto) const;
    QString formatValue(SerialDisplayRadix radix, int dataBits) const;
    QString asciiChar() const;
    QString statusText() const;
};

struct SerialDecodedPacket {
    int busId = 0;
    double startTimeMs = 0.0;
    double endTimeMs = 0.0;
    int firstFrameIdx = 0;
    int frameCount = 0;
    int errorCount = 0;
    QString hexText;
    QString asciiText;
    QString statusText;
};

struct SerialDecodeResult {
    bool valid = false;
    bool overviewTooCoarse = false;
    bool partial = false;
    bool fromDiskCache = false;
    double sampleRate = 0.0;
    double samplesPerBit = 0.0;
    QString summaryNote;
    QVector<SerialDecodedFrame> frames;
    QVector<SerialDecodedPacket> packets;
    std::shared_ptr<const SerialDecodeStore> store;

    int totalErrorFrames() const;
    bool isPaged() const { return store != nullptr; }
    quint64 frameCount() const { return store ? store->frameCount() : quint64(frames.size()); }
    quint64 packetCount() const { return store ? store->packetCount() : quint64(packets.size()); }
    quint64 totalErrorFrameCount() const { return store ? store->errorFrameCount() : quint64(totalErrorFrames()); }
    bool hasAnyFrames() const { return frameCount() > 0; }
    SerialDecodedFrame frameAt(quint64 idx) const;
    SerialDecodedPacket packetHeaderAt(quint64 idx) const;
    QString formatPacketHex(quint64 idx, int dataBits, int maxFrames = 64) const;
    QString formatPacketAscii(quint64 idx, int maxFrames = 64) const;
    QString formatPacketModbus(quint64 idx, bool *outCrcError = nullptr) const;
};
Q_DECLARE_METATYPE(SerialDecodeResult)

// 流式单总线状态机解码器：支持分块/跨分段无缝解码、485 高阻迟滞消抖、单端/差分原生 int16 SIMD 快路径与外存流式回调
class SerialBusStreamDecoder
{
public:
    using CompactFrameSink = std::function<void(const CompactSerialFrame *frames, size_t count)>;

    void begin(int busId, const SerialDecoderConfig &cfg, double sampleRate, double baseTimeMs = 0.0);
    // 可选：启用紧凑流式回调（每批 4096 帧推送，零大内存 QVector 累积）
    void setCompactSink(CompactFrameSink sink);
    void flushCompactSink() { flushCompactBatch(); }
    // 喂入单端 (pos) 或差分 (pos - neg) 物理电压块
    void feed(const double *pos, const double *neg, int count, quint64 firstGlobalSample,
              const std::atomic_bool *cancel = nullptr);
    // 零分配单端 int16 直通快路径（支持 32-wide AVX2 / 8-wide SSE2 空闲跳扫与位中点快速判决，跨块 100% 精确）
    void feedRawI16(const qint16 *src, int count, quint64 firstGlobalSample, double scale, double offset,
                    const std::atomic_bool *cancel = nullptr);
    // 零分配双通道差分 (A - B) int16 直通快路径（消除 4× double 膨胀与标量转换）
    void feedDiffRawI16(const qint16 *srcA, double scaleA, double offsetA,
                        const qint16 *srcB, double scaleB, double offsetB,
                        int count, quint64 firstGlobalSample,
                        const std::atomic_bool *cancel = nullptr);
    // .ovw 稀疏剪枝安全跳过严格空闲 Mark 区间
    void skipStrictMarkGap(quint64 nextGlobalSample);
    void finish();

    const QVector<SerialDecodedFrame> &frames() const { return m_frames; }
    QVector<SerialDecodedFrame> takeFrames() { return std::move(m_frames); }
    quint64 emittedFrameCount() const { return m_emittedFrames; }

private:
    enum class State { Idle, InFrame, ResyncHigh };

    bool tryResolveLogic(double v, int *outLogic);
    int sampleLogicBit(quint64 targetIdx) const;
    double sampleAtHistory(quint64 globalIdx) const;
    void trimHistory(quint64 keepFromGlobal);
    void emitFrame(quint64 startSample, quint64 endSample,
                   double startTimeMs, double endTimeMs,
                   quint16 value, bool parityErr, bool framingErr, bool isBreak);
    void flushCompactBatch();
    void processLoop();

    int m_busId = 0;
    SerialDecoderConfig m_cfg;
    double m_sampleRate = 1000000.0;
    double m_baseTimeMs = 0.0;
    double m_spb = 0.0;
    double m_vHi = 1.85;
    double m_vLo = 1.45;
    int m_glitchMinSamples = 1;
    int m_highZIdleSamples = 1;

    // 最近样本滑动缓冲，起始于 m_histStartSample
    QVector<double> m_histV;
    quint64 m_histStartSample = 0;
    quint64 m_totalSamplesFed = 0;

    // 迟滞滤波 + 去毛刺输出逻辑序列（与 m_histV 对齐）
    int m_rawState = 1;
    int m_deadZoneRun = 0;
    int m_stableLogic = 1;
    int m_pendingLogic = 1;
    int m_pendingCount = 0;
    QVector<quint8> m_logicHist;

    State m_state = State::Idle;
    quint64 m_cursor = 0;
    bool m_eof = false;

    QVector<SerialDecodedFrame> m_frames;
    CompactFrameSink m_compactSink;
    std::vector<CompactSerialFrame> m_compactBatch;
    quint64 m_emittedFrames = 0;
};

namespace SerialDecoder
{
QVector<int> standardBaudRates();

double estimateThreshold(const QVector<double> &samples, double *outHysteresis = nullptr);

int estimateBaudRate(const QVector<double> &samples, double sampleRate,
                     double thresholdV, double hysteresisV, bool invertLogic,
                     double *outDetectedBaud = nullptr);

quint16 computeModbusCrc16(const quint8 *data, int len);

QString formatModbusRtuPacket(const QVector<quint8> &bytes, bool *outCrcError = nullptr);

QVector<SerialDecodedPacket> buildPackets(const QVector<SerialDecodedFrame> &frames,
                                          int baudRate, int dataBits,
                                          SerialParity parity, double stopBits,
                                          double packetGapChars,
                                          bool decodeModbusRtu = false);

SerialDecodeResult decodeBuffer(const SerialDecoderConfig &cfg,
                                double sampleRate,
                                double baseTimeMs,
                                const QVector<double> &chAPhys,
                                const QVector<double> &chBPhys = {},
                                const QVector<double> &rxAPhys = {},
                                const QVector<double> &rxBPhys = {});

struct RawChannelInput {
    QVector<qint16> samples;
    ChannelConditionParams cparams{};
    int sampleCount = -1; // < 0 表示使用 samples.size()，避免 GUI 线程 mid() 深拷贝
    int effectiveCount() const { return (sampleCount >= 0 && sampleCount <= samples.size()) ? sampleCount : samples.size(); }
};

SerialDecodeResult decodeRawCapture(
    const SerialDecoderConfig &cfg,
    double sampleRate,
    double baseTimeMs,
    const RawChannelInput &chA,
    const RawChannelInput &chB = {},
    const RawChannelInput &rxA = {},
    const RawChannelInput &rxB = {});

struct ChannelScaling {
    double scale = 1.0;
    bool inverted = false;
    bool grounded = false;
    double offset = 0.0;
};

struct FullDecodeProgressInfo {
    int percent = 0;
    quint64 scannedSamples = 0;
    quint64 totalSamples = 0;
    quint64 skippedIdleSamples = 0;
    quint64 bytesRead = 0;
    quint64 decodedItems = 0;
    quint64 decodedGroups = 0;
    double throughputMBs = 0.0;
    double etaSeconds = -1.0;
    bool cacheHit = false;
    QString stageText;
};

SerialDecodeResult decodeSmbRecording(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(int percent)> &onProgress = nullptr);

SerialDecodeResult decodeSmbRecordingEx(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(const FullDecodeProgressInfo &info)> &onProgress = nullptr,
    const std::function<void(const std::shared_ptr<const SerialDecodeStore> &store)> &onStoreReady = nullptr,
    bool usePersistentCache = true,
    bool forceReparse = false);

// 测试/验证辅助：合成协议物理波形（支持 UART/232/485 差分+高阻噪声+毛刺/422 双工）
void synthesizeTestWaveform(SerialProtocol protocol,
                            const QByteArray &txBytes,
                            const QByteArray &rxBytes,
                            int baudRate,
                            double sampleRate,
                            SerialParity parity,
                            double stopBits,
                            QVector<double> &outChA,
                            QVector<double> &outChB,
                            QVector<double> &outRxA,
                            QVector<double> &outRxB,
                            bool injectHighZNoise = false,
                            bool injectParityErrOnFirst = false,
                            bool injectFrameErrOnSecond = false);
} // namespace SerialDecoder

#endif // SERIAL_DECODER_H
