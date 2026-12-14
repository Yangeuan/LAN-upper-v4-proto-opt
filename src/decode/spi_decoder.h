#ifndef SPI_DECODER_H
#define SPI_DECODER_H

#include "protocol_decode_store.h"
#include "scope_dsp.h"
#include "serial_decoder.h"
#include "smb_record_reader.h"

#include <QMetaType>
#include <QString>
#include <QVector>
#include <array>
#include <atomic>
#include <functional>

enum class ProtocolBusKind : int {
    Serial   = 0,
    Spi      = 1,
    I2c      = 2,
    Can      = 3,
    Arinc429 = 4,
    Mil1553  = 5
};
Q_DECLARE_METATYPE(ProtocolBusKind)

inline bool isGenericBusKind(ProtocolBusKind bus)
{
    return bus == ProtocolBusKind::I2c || bus == ProtocolBusKind::Can ||
           bus == ProtocolBusKind::Arinc429 || bus == ProtocolBusKind::Mil1553;
}

struct SpiDecoderConfig {
    bool enabled = false;

    // 通道映射：SCLK 必选 (0..31)，MOSI / MISO / CS 为 -1 表示禁用/无片选
    int sclkCh = 0;
    int mosiCh = 1;
    int misoCh = 2;
    int csCh   = 3;

    // 协议参数：Mode 0=(0,0), Mode 1=(0,1), Mode 2=(1,0), Mode 3=(1,1)
    int cpol = 0;
    int cpha = 0;
    int wordBits = 8; // 4..32
    SerialBitOrder bitOrder = SerialBitOrder::MsbFirst;
    bool csActiveLow = true;
    double idleTimeoutUs = 10.0; // 无 CS 模式下距上一采样沿空闲超时分帧 (µs，支持 0.05 等亚微秒)

    // 电平判决：默认共用 thresholdV，勾选 perChannelThreshold 后四路独立阈值生效
    double thresholdV = 1.65;
    double hysteresisV = 0.20;
    bool perChannelThreshold = false;
    double sclkThreshV = 1.65;
    double mosiThreshV = 1.65;
    double misoThreshV = 1.65;
    double csThreshV   = 1.65;

    // 显示开关
    SerialDisplayRadix radix = SerialDisplayRadix::Hex;
    bool showBusOverlay = true;
    bool showThresholdLine = false;

    bool hasMosi() const { return mosiCh >= 0 && mosiCh < 32; }
    bool hasMiso() const { return misoCh >= 0 && misoCh < 32; }
    bool hasCs() const { return csCh >= 0 && csCh < 32; }

    int spiMode() const { return ((cpol & 1) << 1) | (cpha & 1); }
    void setSpiMode(int mode)
    {
        cpol = (mode >> 1) & 1;
        cpha = mode & 1;
    }

    double effectiveSclkThresh() const { return perChannelThreshold ? sclkThreshV : thresholdV; }
    double effectiveMosiThresh() const { return perChannelThreshold ? mosiThreshV : thresholdV; }
    double effectiveMisoThresh() const { return perChannelThreshold ? misoThreshV : thresholdV; }
    double effectiveCsThresh() const { return perChannelThreshold ? csThreshV : thresholdV; }

    bool isChannelConfigValid(int maxChannels = 32) const
    {
        if (sclkCh < 0 || sclkCh >= maxChannels) return false;
        const bool mosiOk = (mosiCh >= 0 && mosiCh < maxChannels);
        const bool misoOk = (misoCh >= 0 && misoCh < maxChannels);
        if (!mosiOk && !misoOk) return false;
        if (mosiCh >= maxChannels || misoCh >= maxChannels) return false;
        if (csCh >= maxChannels) return false;
        if (csCh >= 0 && csCh == sclkCh) return false;
        return true;
    }

    quint32 requiredChannelMask() const;
};
Q_DECLARE_METATYPE(SpiDecoderConfig)

struct SpiDecodedWord {
    int transactionId = 0;
    quint64 startSample = 0; // 无损样点下标（用于直接换算 1 ns 绝对时刻）
    quint64 endSample = 0;
    double startTimeMs = 0.0;
    double endTimeMs = 0.0;
    bool hasMosi = false;
    quint32 mosiValue = 0;
    bool hasMiso = false;
    quint32 misoValue = 0;
    int bitCount = 0;
    bool incompleteWord = false;
    bool clkGlitchWarning = false;

    bool hasError() const { return incompleteWord || clkGlitchWarning; }
    QString formatMosi(SerialDisplayRadix radix, int configuredWordBits) const;
    QString formatMiso(SerialDisplayRadix radix, int configuredWordBits) const;
    QString asciiPairText(int configuredWordBits = 8) const;
    QString statusText() const;
};

struct SpiDecodedTransaction {
    int transactionId = 0;
    quint64 startSample = 0;
    quint64 endSample = 0;
    double startTimeMs = 0.0;
    double endTimeMs = 0.0;
    int firstWordIdx = 0;
    int wordCount = 0;
    int errorCount = 0;
    QString mosiHexText;
    QString misoHexText;
    QString mosiAsciiText;
    QString misoAsciiText;
    QString statusText;

    bool hasError() const { return errorCount > 0; }
};

struct SpiDecodeResult {
    bool valid = false;
    bool overviewTooCoarse = false;
    bool partial = false;
    bool fromDiskCache = false;
    double sampleRate = 0.0;
    double measuredSclkHz = 0.0;
    double samplesPerSclk = 0.0;
    double maxWordDurationMs = 0.0;
    QString summaryNote;
    QVector<SpiDecodedWord> words;
    QVector<SpiDecodedTransaction> transactions;
    std::shared_ptr<const SpiDecodeStore> store;

    int totalErrorWords() const;
    bool isPaged() const { return store != nullptr; }
    quint64 wordCount() const { return store ? store->wordCount() : quint64(words.size()); }
    quint64 transactionCount() const { return store ? store->transactionCount() : quint64(transactions.size()); }
    quint64 totalErrorWordCount() const { return store ? store->errorWordCount() : quint64(totalErrorWords()); }
    bool hasAnyWords() const { return wordCount() > 0; }
    SpiDecodedWord wordAt(quint64 idx) const;
    SpiDecodedTransaction transactionHeaderAt(quint64 idx) const;
    QString formatTxData(quint64 idx, bool isMosi, SerialDisplayRadix radix, int wordBits, int maxWords = 64) const;
    QString formatTxAscii(quint64 idx, bool hasMosi, bool hasMiso, int wordBits, int maxWords = 64) const;
};
Q_DECLARE_METATYPE(SpiDecodeResult)

// 流式 SPI 状态机解码器：四路等延迟（matched-latency）迟滞去毛刺，支持跨分段无缝流式解码
class SpiBusStreamDecoder
{
public:
    struct RawChannelSpec {
        double scale = 1.0;
        double offset = 0.0;
        bool grounded = false;
    };

    using CompactWordSink = std::function<void(const CompactSpiWord *words, size_t count)>;
    using CompactTxSink   = std::function<void(const CompactSpiTransaction *txs, size_t count)>;

    void begin(const SpiDecoderConfig &cfg, double sampleRate, double baseTimeMs = 0.0);
    // 可选：启用紧凑外存流式回调（零 QString 预拼接、零百 GB OOM）
    void setCompactSinks(CompactWordSink wordSink, CompactTxSink txSink,
                         quint64 initialGlobalWordIdx = 0, quint32 initialTxId = 0);
    void flushCompactSink() { flushCompactBatches(); }
    // mosi / miso / cs 传 nullptr 表示该信号未启用
    void feed(const double *sclk,
              const double *mosi,
              const double *miso,
              const double *cs,
              int count,
              quint64 firstGlobalSample,
              const std::atomic_bool *cancel = nullptr);
    // 零分配 int16 直通快路径（32-wide AVX2/SSE2 空闲 + 激活态双通道边沿跳扫 + O(N) 单调懒求值 MOSI/MISO）
    void feedRawI16(const qint16 *sclk, const RawChannelSpec &sclkSpec,
                    const qint16 *mosi, const RawChannelSpec &mosiSpec,
                    const qint16 *miso, const RawChannelSpec &misoSpec,
                    const qint16 *cs, const RawChannelSpec &csSpec,
                    int count, quint64 firstGlobalSample,
                    const std::atomic_bool *cancel = nullptr);
    // .ovw 稀疏剪枝安全跳过严格 CS 空闲区间（或无 CS 严格静止 SCLK 区间）
    void skipStrictIdleGap(quint64 nextGlobalSample, int steadySclkLogic, int steadyCsLogic);
    void finish();

    const QVector<SpiDecodedWord> &words() const { return m_words; }
    const QVector<SpiDecodedTransaction> &transactions() const { return m_transactions; }
    QVector<SpiDecodedWord> takeWords() { return std::move(m_words); }
    QVector<SpiDecodedTransaction> takeTransactions() { return std::move(m_transactions); }
    quint64 emittedWordCount() const { return m_emittedWords; }
    quint64 emittedTxCount() const { return m_emittedTxs; }
    const QVector<double> &halfPeriodSamples() const { return m_halfPeriodSamples; }
    double maxWordDurationMs() const { return m_maxWordDurationMs; }
    void fillResultMeta(SpiDecodeResult &out) const;
    static void computeSignalMeta(double sampleRate, const QVector<double> &halfPeriods,
                                  double maxWordDurMs, SpiDecodeResult &out);

private:
    struct MatchedChannelFilter {
        double vHi = 1.85;
        double vLo = 1.45;
        bool initialized = false;
        int schmittState = 0;
        // 3-point sliding window for matched 1-sample spike rejection (1-sample constant delay)
        int hist[2]{0, 0};
        quint64 histSample[2]{0, 0};
        int histCount = 0;
        bool glitchDetected = false;

        void init(double threshV, double hystV, int defaultIdle);
        // Pushes sample at globalIdx; returns true and writes delayed filtered sample when ready
        bool push(double v, quint64 globalIdx, int &outLogic, quint64 &outSampleIdx, bool &outGlitch);
        bool flushLast(int &outLogic, quint64 &outSampleIdx);
    };

    void processAlignedSample(quint64 sampleIdx, int sclk, int mosi, int miso, int cs, bool sclkGlitch);
    void startNewTransaction(quint64 startSample);
    void flushIncompleteWord(quint64 endSample);
    void closeActiveTransaction(quint64 endSample);
    void flushCompactBatches();
    double sampleToMs(quint64 sampleIdx) const;

    SpiDecoderConfig m_cfg;
    double m_sampleRate = 1000000.0;
    double m_baseTimeMs = 0.0;
    quint64 m_idleTimeoutSamples = 10;

    MatchedChannelFilter m_sclkFilter;
    MatchedChannelFilter m_mosiFilter;
    MatchedChannelFilter m_misoFilter;
    MatchedChannelFilter m_csFilter;

    bool m_hasPrevSample = false;
    int m_prevSclk = 0;
    int m_prevCs = 1;
    quint64 m_lastProcessedSample = 0;

    bool m_inTransaction = false;
    int m_nextTransactionId = 0;
    int m_activeTxIndex = -1;
    quint64 m_lastSampleEdgeIdx = 0;
    bool m_hasSampleEdgeInTx = false;

    int m_bitAccCount = 0;
    quint32 m_mosiShift = 0;
    quint32 m_misoShift = 0;
    quint64 m_wordStartSample = 0;
    quint64 m_wordLastEdgeSample = 0;
    bool m_wordGlitchFlag = false;

    quint64 m_prevRisingSample = 0;
    bool m_hasPrevRising = false;
    quint64 m_prevFallingSample = 0;
    bool m_hasPrevFalling = false;
    QVector<double> m_halfPeriodSamples; // 用于稳健统计实测 SCLK 周期
    double m_maxWordDurationMs = 0.0;

    QVector<SpiDecodedWord> m_words;
    QVector<SpiDecodedTransaction> m_transactions;

    // 流式紧凑模式（m_compactMode == true 时零 QString 预拼接、零大内存累积）
    bool m_compactMode = false;
    CompactWordSink m_compactWordSink;
    CompactTxSink m_compactTxSink;
    std::vector<CompactSpiWord> m_compactWordBatch;
    std::vector<CompactSpiTransaction> m_compactTxBatch;
    CompactSpiTransaction m_activeCompactTx{};
    bool m_hasActiveCompactLastWord = false;
    CompactSpiWord m_activeCompactLastWord{};
    quint64 m_emittedWords = 0;
    quint64 m_emittedTxs = 0;
    quint64 m_globalWordCursor = 0;
};

namespace SpiDecoder
{
using RawChannelInput = SerialDecoder::RawChannelInput;
using ChannelScaling = SerialDecoder::ChannelScaling;

double estimateThreshold(const QVector<double> &samples, double *outHysteresis = nullptr);

QString formatValue(quint32 val, SerialDisplayRadix radix, int bits);

// 统一时间格式化：支持 ns (< 1 µs)、µs、ms、s，并预留 baseEpochNs 供二期绝对时标直接启用
QString formatTimestampMs(double ms, qint64 baseEpochNs = -1);

SpiDecodeResult decodeBuffer(const SpiDecoderConfig &cfg,
                             double sampleRate,
                             double baseTimeMs,
                             const QVector<double> &sclkPhys,
                             const QVector<double> &mosiPhys = {},
                             const QVector<double> &misoPhys = {},
                             const QVector<double> &csPhys = {});

SpiDecodeResult decodeRawCapture(const SpiDecoderConfig &cfg,
                                 double sampleRate,
                                 double baseTimeMs,
                                 const RawChannelInput &sclk,
                                 const RawChannelInput &mosi = {},
                                 const RawChannelInput &miso = {},
                                 const RawChannelInput &cs = {});

SpiDecodeResult decodeSmbRecording(const SmbReplayRecording &record,
                                   const SpiDecoderConfig &cfg,
                                   const std::array<ChannelScaling, 32> &scaling,
                                   double triggerTimeMs,
                                   const std::atomic_bool *cancel = nullptr,
                                   const std::function<void(int percent)> &onProgress = nullptr);

SpiDecodeResult decodeSmbRecordingEx(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress = nullptr,
    const std::function<void(const std::shared_ptr<const SpiDecodeStore> &store)> &onStoreReady = nullptr,
    bool usePersistentCache = true,
    bool forceReparse = false);

struct SpiSynthTransaction {
    QVector<quint32> mosiWords;
    QVector<quint32> misoWords;
    int truncateLastWordBits = 0; // >0 时将最后一个字截断为指定 bit 数以模拟 CS 提前释放残缺字
};

void synthesizeTestWaveform(const SpiDecoderConfig &cfg,
                            const QVector<SpiSynthTransaction> &transactions,
                            double sclkHz,
                            double sampleRate,
                            QVector<double> &outSclk,
                            QVector<double> &outMosi,
                            QVector<double> &outMiso,
                            QVector<double> &outCs,
                            bool injectSingleSampleGlitch = false,
                            double highV = 3.3,
                            double lowV = 0.0,
                            double sclkHighV = -1.0);
} // namespace SpiDecoder

#endif // SPI_DECODER_H
