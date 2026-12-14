#ifndef PROTOCOL_DECODE_STORE_H
#define PROTOCOL_DECODE_STORE_H

#include <QMutex>
#include <QString>
#include <QVector>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

// ============================================================================
// 紧凑定长 POD 记录（无堆分配 QString，支持百 GB ~ TB 级十亿帧零 OOM 外存分页）
// ============================================================================

struct CompactSerialFrame {
    quint64 startSample = 0;   // 8 B：无损样点索引（用于 O(1) 换算相对/1ns 绝对时间）
    quint32 spanSamples = 1;   // 4 B：endSample = startSample + spanSamples
    quint16 value = 0;         // 2 B：5..9 位数据值
    quint8  busId = 0;         // 1 B：0 = 主/TX, 1 = RX
    quint8  flags = 0;         // 1 B：bit0=parityErr, bit1=framingErr, bit2=isBreak

    static constexpr quint8 FlagParityErr  = 0x01u;
    static constexpr quint8 FlagFramingErr = 0x02u;
    static constexpr quint8 FlagBreak      = 0x04u;

    bool parityError() const { return (flags & FlagParityErr) != 0; }
    bool framingError() const { return (flags & FlagFramingErr) != 0; }
    bool isBreak() const { return (flags & FlagBreak) != 0; }
    bool hasError() const { return (flags & (FlagParityErr | FlagFramingErr | FlagBreak)) != 0; }
    quint64 endSample() const { return startSample + quint64(spanSamples); }
};
static_assert(sizeof(CompactSerialFrame) == 16, "CompactSerialFrame must be 16-byte POD");

struct CompactSerialPacket {
    quint64 startSample = 0;   // 8 B
    quint64 endSample = 0;     // 8 B
    quint64 firstFrameIdx = 0; // 8 B（64 位索引，突破 Qt5 QVector 32 位上限）
    quint32 frameCount = 0;    // 4 B
    quint16 errorCount = 0;    // 2 B（单包上限 4096 帧，不会溢出）
    quint8  busId = 0;         // 1 B
    quint8  flags = 0;         // 1 B：bit0=hasError

    bool hasError() const { return errorCount > 0 || (flags & 0x01u) != 0; }
};
static_assert(sizeof(CompactSerialPacket) == 32, "CompactSerialPacket must be 32-byte POD");

struct CompactSpiWord {
    quint64 startSample = 0;   // 8 B
    quint32 spanSamples = 1;   // 4 B
    quint32 transactionId = 0; // 4 B（支持 42 亿笔事务）
    quint32 mosiValue = 0;     // 4 B
    quint32 misoValue = 0;     // 4 B
    quint8  bitCount = 8;      // 1 B
    quint8  flags = 0;         // 1 B：bit0=hasMosi, bit1=hasMiso, bit2=incomplete, bit3=glitch
    quint16 reserved = 0;      // 2 B

    static constexpr quint8 FlagHasMosi    = 0x01u;
    static constexpr quint8 FlagHasMiso    = 0x02u;
    static constexpr quint8 FlagIncomplete = 0x04u;
    static constexpr quint8 FlagClkGlitch  = 0x08u;

    bool hasMosi() const { return (flags & FlagHasMosi) != 0; }
    bool hasMiso() const { return (flags & FlagHasMiso) != 0; }
    bool incompleteWord() const { return (flags & FlagIncomplete) != 0; }
    bool clkGlitchWarning() const { return (flags & FlagClkGlitch) != 0; }
    bool hasError() const { return (flags & (FlagIncomplete | FlagClkGlitch)) != 0; }
    quint64 endSample() const { return startSample + quint64(spanSamples); }
};
static_assert(sizeof(CompactSpiWord) == 32, "CompactSpiWord must be 32-byte POD");

struct CompactSpiTransaction {
    quint64 startSample = 0;   // 8 B
    quint64 endSample = 0;     // 8 B
    quint64 firstWordIdx = 0;  // 8 B（64 位索引）
    quint32 wordCount = 0;     // 4 B
    quint32 errorCount = 0;    // 4 B

    bool hasError() const { return errorCount > 0; }
};
static_assert(sizeof(CompactSpiTransaction) == 32, "CompactSpiTransaction must be 32-byte POD");

struct CompactBusFrame {
    quint64 startSample  = 0;  // 8 B：全局无损样点起点
    quint32 spanSamples  = 1;  // 4 B：endSample = startSample + spanSamples
    quint32 primaryId    = 0;  // 4 B：I2C 7/10b Addr | CAN 11/29b ID | A429 Label | 1553 RT
    quint8  data[8]{};         // 8 B：CAN 0..8B | I2C 前 8B | A429(data19+sdi+ssm+par) | 1553(par+manch+rtResp01Us+wc)
    quint16 totalDataLen = 0;  // 2 B：I2C 总字节数 | CAN DLC | A429 bitCount | 1553 保留
    quint16 auxMeta      = 0;  // 2 B：CAN rxCrc15 | 1553 payload16 | I2C 首异常字节索引
    quint8  busKind      = 0;  // 1 B：ProtocolBusKind (2=I2C, 3=CAN, 4=A429, 5=1553)
    quint8  subKind      = 0;  // 1 B：子类型/方向/帧种类位掩码
    quint8  flags        = 0;  // 1 B：bit0 = hasError
    quint8  errMask      = 0;  // 1 B：具体错误原因位掩码

    static constexpr quint8 FlagHasError = 0x01u;
    bool hasError() const { return (flags & FlagHasError) != 0 || errMask != 0; }
    quint64 endSample() const { return startSample + quint64(spanSamples); }
};
static_assert(sizeof(CompactBusFrame) == 32, "CompactBusFrame must be 32-byte POD");

// ============================================================================
// 线程安全分页 POD 存储（支持写端顺序追加 + 读端并发 4 MiB LRU 页缓存随机读）
// 兼容 Win7 SP1+，无 Qt5 2 GiB 容器上限
// ============================================================================
class PagedPodStream
{
public:
    explicit PagedPodStream(quint32 recordSizeBytes);
    ~PagedPodStream();

    PagedPodStream(const PagedPodStream &) = delete;
    PagedPodStream &operator=(const PagedPodStream &) = delete;

    // 创建可写流（若 filePath 非空则直接写盘以支持流式读取与持久化缓存）
    bool openForWrite(const QString &filePath);
    // 打开已完成的只读持久化缓存文件
    bool openForReadOnly(const QString &filePath, quint64 recordCount);

    // 写端接口（单写者线程调用）
    bool appendBatch(const void *data, quint64 count);
    bool flushWriter();
    void closeWriter();

    // 读端接口（多读线程/GUI 线程安全，与单写者可并发！）
    quint64 publishedCount() const { return m_publishedCount.load(std::memory_order_acquire); }
    quint64 writtenCount() const { return m_writtenCount; }
    void closeAll();
    bool readOne(quint64 index, void *outRecord) const;
    quint64 readRange(quint64 firstIndex, quint64 count, void *outBuf) const;

    const QString &filePath() const { return m_filePath; }
    bool isDiskBacked() const { return m_diskBacked; }

private:
    static constexpr quint32 kPageBytes = 65536u;       // 64 KiB/页
    static constexpr int     kMaxCachedPages = 64;      // 4 MiB 常驻页缓存

    struct CachedPage {
        quint64 pageIdx = 0;
        quint32 validBytes = 0;
        quint64 lastUse = 0;
        std::vector<quint8> bytes;
    };

    bool ensureReaderOpenLocked() const;
    bool loadPageLocked(quint64 pageIdx, CachedPage &slot) const;

    quint32 m_recSize = 16;
    quint32 m_recsPerPage = 4096;
    QString m_filePath;
    bool m_diskBacked = false;
    std::atomic<quint64> m_publishedCount{0};
    quint64 m_writtenCount = 0;

    // 写端状态（仅写线程访问）
    void *m_writeHandle = nullptr; // Win32 HANDLE 或 FILE*
    std::vector<quint8> m_writeBuf;

    // 读端状态（m_readMutex 保护）
    mutable QMutex m_readMutex;
    mutable void *m_readHandle = nullptr;
    mutable std::vector<CachedPage> m_pages;
    mutable quint64 m_lruClock = 0;
};

// ============================================================================
// 串口 / SPI 统一外存解码数据集（可边解边看 + 持久化 .wddec 缓存 + 秒级重开）
// ============================================================================
class SerialDecodeStore
{
public:
    SerialDecodeStore();
    ~SerialDecodeStore();

    bool beginStreaming(const QString &cacheKey,
                        double sampleRate,
                        double baseTimeMs,
                        int protocol,
                        int baudRate,
                        int dataBits,
                        int parity,
                        double stopBits,
                        double packetGapChars,
                        bool hasRx);

    bool appendFrames(const CompactSerialFrame *frames, quint64 count);
    bool appendPackets(const CompactSerialPacket *packets, quint64 count);
    void flushProgress(quint64 scannedSamples, quint64 skippedIdleSamples, quint64 totalSamples);
    bool finalizeAndPersist(const QString &summaryNote, double elapsedMs);
    void markPartialFinished(const QString &summaryNote, double elapsedMs);

    static std::shared_ptr<SerialDecodeStore> tryOpenCached(const QString &cacheKey,
                                                            double expectedBaseTimeMs);

    // 读端线程安全查询
    quint64 frameCount() const { return m_frames.publishedCount(); }
    quint64 packetCount() const { return m_packets.publishedCount(); }
    quint64 errorFrameCount() const { return m_errorFrames.load(std::memory_order_acquire); }
    quint64 errorPacketCount() const { return m_errorPackets.load(std::memory_order_acquire); }
    bool isComplete() const { return m_complete.load(std::memory_order_acquire); }
    bool isStreaming() const { return m_streaming.load(std::memory_order_acquire); }

    double sampleRate() const { return m_sampleRate; }
    double baseTimeMs() const { return m_baseTimeMs; }
    double samplesPerBit() const { return m_baudRate > 0 ? m_sampleRate / double(m_baudRate) : 0.0; }
    int protocol() const { return m_protocol; }
    int baudRate() const { return m_baudRate; }
    int dataBits() const { return m_dataBits; }
    quint64 skippedIdleSamples() const { return m_skippedIdleSamples.load(std::memory_order_acquire); }
    quint64 totalSamples() const { return m_totalSamples.load(std::memory_order_acquire); }
    double elapsedMs() const { return m_elapsedMs; }
    QString summaryNote() const;
    const QString &cacheKey() const { return m_cacheKey; }

    bool readFrame(quint64 idx, CompactSerialFrame &out) const;
    quint64 readFrames(quint64 firstIdx, quint64 count, CompactSerialFrame *out) const;
    bool readPacket(quint64 idx, CompactSerialPacket &out) const;

    double sampleToMs(quint64 sampleIdx) const
    {
        return m_baseTimeMs + double(sampleIdx) * 1000.0 / (m_sampleRate > 0.0 ? m_sampleRate : 1.0);
    }

    // O(log N) 二分定位
    quint64 lowerBoundFrameByTime(double timeMs) const;
    quint64 lowerBoundPacketByEndTime(double timeMs) const;
    quint64 lowerBoundPacketByStartTime(double timeMs) const;
    bool anyPacketErrorInRange(quint64 loPkt, quint64 hiPkt) const;

    // 按需格式化单包 HEX / ASCII（绝不整表预生成 QString）
    QString formatPacketHex(quint64 pktIdx, int maxFrames = 64) const;
    QString formatPacketAscii(quint64 pktIdx, int maxFrames = 64) const;

private:
    static constexpr quint64 kErrBlockShift = 6; // 每 64 包 1 bit 错误摘要位图

    QString m_cacheKey;
    QString m_basePath;
    double m_sampleRate = 1000000.0;
    double m_baseTimeMs = 0.0;
    int m_protocol = 0;
    int m_baudRate = 115200;
    int m_dataBits = 8;
    int m_parity = 0;
    double m_stopBits = 1.0;
    double m_packetGapChars = 3.5;
    bool m_hasRx = false;
    double m_elapsedMs = 0.0;

    mutable QMutex m_metaMutex;
    QString m_summaryNote;
    std::vector<quint8> m_pktErrBitmap; // 受 m_metaMutex 保护

    std::atomic<quint64> m_errorFrames{0};
    std::atomic<quint64> m_errorPackets{0};
    std::atomic<quint64> m_scannedSamples{0};
    std::atomic<quint64> m_skippedIdleSamples{0};
    std::atomic<quint64> m_totalSamples{0};
    std::atomic<bool> m_complete{false};
    std::atomic<bool> m_streaming{false};

    PagedPodStream m_frames;
    PagedPodStream m_packets;
};

class SpiDecodeStore
{
public:
    SpiDecodeStore();
    ~SpiDecodeStore();

    bool beginStreaming(const QString &cacheKey,
                        double sampleRate,
                        double baseTimeMs,
                        int wordBits,
                        bool hasMosi,
                        bool hasMiso,
                        bool hasCs);

    bool appendWords(const CompactSpiWord *words, quint64 count);
    bool appendTransactions(const CompactSpiTransaction *txs, quint64 count);
    void updateSignalMeta(double measuredSclkHz, double samplesPerSclk, double maxWordDurationMs);
    void flushProgress(quint64 scannedSamples, quint64 skippedIdleSamples, quint64 totalSamples);
    bool finalizeAndPersist(const QString &summaryNote, double elapsedMs);
    void markPartialFinished(const QString &summaryNote, double elapsedMs);

    static std::shared_ptr<SpiDecodeStore> tryOpenCached(const QString &cacheKey,
                                                         double expectedBaseTimeMs);

    quint64 wordCount() const { return m_words.publishedCount(); }
    quint64 transactionCount() const { return m_txs.publishedCount(); }
    quint64 errorWordCount() const { return m_errorWords.load(std::memory_order_acquire); }
    quint64 errorTransactionCount() const { return m_errorTxs.load(std::memory_order_acquire); }
    bool isComplete() const { return m_complete.load(std::memory_order_acquire); }
    bool isStreaming() const { return m_streaming.load(std::memory_order_acquire); }

    double sampleRate() const { return m_sampleRate; }
    double baseTimeMs() const { return m_baseTimeMs; }
    int wordBits() const { return m_wordBits; }
    bool hasMosi() const { return m_hasMosi; }
    bool hasMiso() const { return m_hasMiso; }
    bool hasCs() const { return m_hasCs; }
    double measuredSclkHz() const;
    double samplesPerSclk() const;
    double maxWordDurationMs() const;
    quint64 skippedIdleSamples() const { return m_skippedIdleSamples.load(std::memory_order_acquire); }
    quint64 totalSamples() const { return m_totalSamples.load(std::memory_order_acquire); }
    double elapsedMs() const { return m_elapsedMs; }
    QString summaryNote() const;
    const QString &cacheKey() const { return m_cacheKey; }

    bool readWord(quint64 idx, CompactSpiWord &out) const;
    quint64 readWords(quint64 firstIdx, quint64 count, CompactSpiWord *out) const;
    bool readTransaction(quint64 idx, CompactSpiTransaction &out) const;

    double sampleToMs(quint64 sampleIdx) const
    {
        return m_baseTimeMs + double(sampleIdx) * 1000.0 / (m_sampleRate > 0.0 ? m_sampleRate : 1.0);
    }

    quint64 lowerBoundWordByTime(double timeMs) const;
    quint64 lowerBoundTxByEndTime(double timeMs) const;
    quint64 lowerBoundTxByFirstWord(quint64 wordIdx) const;
    bool anyTxErrorInRange(quint64 loTx, quint64 hiTx) const;

    // 按需懒格式化单笔事务（仅格式化屏幕可见行或导出流）
    QString formatTxHex(quint64 txIdx, bool isMosi, int maxWords = 64) const;
    QString formatTxAscii(quint64 txIdx, bool isMosi, int maxWords = 64) const;

private:
    static constexpr quint64 kErrBlockShift = 6;

    QString m_cacheKey;
    QString m_basePath;
    double m_sampleRate = 1000000.0;
    double m_baseTimeMs = 0.0;
    int m_wordBits = 8;
    bool m_hasMosi = true;
    bool m_hasMiso = true;
    bool m_hasCs = true;
    double m_elapsedMs = 0.0;

    mutable QMutex m_metaMutex;
    double m_measuredSclkHz = 0.0;
    double m_samplesPerSclk = 0.0;
    double m_maxWordDurationMs = 0.0;
    QString m_summaryNote;
    std::vector<quint8> m_txErrBitmap;

    std::atomic<quint64> m_errorWords{0};
    std::atomic<quint64> m_errorTxs{0};
    std::atomic<quint64> m_scannedSamples{0};
    std::atomic<quint64> m_skippedIdleSamples{0};
    std::atomic<quint64> m_totalSamples{0};
    std::atomic<bool> m_complete{false};
    std::atomic<bool> m_streaming{false};

    PagedPodStream m_words;
    PagedPodStream m_txs;
};

class BusDecodeStore
{
public:
    BusDecodeStore();
    ~BusDecodeStore();

    bool beginStreaming(const QString &cacheKey,
                        int busKind,
                        double sampleRate,
                        double baseTimeMs,
                        int radix,
                        quint32 formatFlags,
                        const QString &dbcPath = QString());

    bool appendFrames(const CompactBusFrame *frames, quint64 count);
    void flushProgress(quint64 scannedSamples, quint64 skippedIdleSamples, quint64 totalSamples);
    bool finalizeAndPersist(const QString &summaryNote, double elapsedMs);
    void markPartialFinished(const QString &summaryNote, double elapsedMs);

    static std::shared_ptr<BusDecodeStore> tryOpenCached(const QString &cacheKey,
                                                         int expectedBusKind,
                                                         double expectedBaseTimeMs);

    quint64 frameCount() const { return m_frames.publishedCount(); }
    quint64 errorFrameCount() const { return m_errorFrames.load(std::memory_order_acquire); }
    bool isComplete() const { return m_complete.load(std::memory_order_acquire); }
    bool isStreaming() const { return m_streaming.load(std::memory_order_acquire); }

    int busKind() const { return m_busKind; }
    double sampleRate() const { return m_sampleRate; }
    double baseTimeMs() const { return m_baseTimeMs; }
    int radix() const { return m_radix; }
    quint32 formatFlags() const { return m_formatFlags; }
    const QString &dbcPath() const { return m_dbcPath; }
    quint64 skippedIdleSamples() const { return m_skippedIdleSamples.load(std::memory_order_acquire); }
    quint64 totalSamples() const { return m_totalSamples.load(std::memory_order_acquire); }
    double elapsedMs() const { return m_elapsedMs; }
    QString summaryNote() const;
    const QString &cacheKey() const { return m_cacheKey; }

    bool readFrame(quint64 idx, CompactBusFrame &out) const;
    quint64 readFrames(quint64 firstIdx, quint64 count, CompactBusFrame *out) const;

    double sampleToMs(quint64 sampleIdx) const
    {
        return m_baseTimeMs + double(sampleIdx) * 1000.0 / (m_sampleRate > 0.0 ? m_sampleRate : 1.0);
    }

    quint64 lowerBoundFrameByTime(double timeMs) const;
    bool anyErrorInRange(quint64 loIdx, quint64 hiIdx) const;

private:
    static constexpr quint64 kErrBlockShift = 6; // 每 64 帧 1 bit 错误摘要位图

    QString m_cacheKey;
    QString m_basePath;
    int m_busKind = 2;
    double m_sampleRate = 1000000.0;
    double m_baseTimeMs = 0.0;
    int m_radix = 0;
    quint32 m_formatFlags = 0;
    QString m_dbcPath;
    double m_elapsedMs = 0.0;

    mutable QMutex m_metaMutex;
    QString m_summaryNote;
    std::vector<quint8> m_errBitmap;

    std::atomic<quint64> m_errorFrames{0};
    std::atomic<quint64> m_scannedSamples{0};
    std::atomic<quint64> m_skippedIdleSamples{0};
    std::atomic<quint64> m_totalSamples{0};
    std::atomic<bool> m_complete{false};
    std::atomic<bool> m_streaming{false};

    PagedPodStream m_frames;
};

// 持久化缓存目录管理
namespace ProtocolDecodeCache {
QString cacheDirectory();
void setCacheDirectoryOverride(const QString &dir); // 供测试隔离使用
void pruneDiskCache(const QString &protectKey = QString());
void clearAll();
}

#endif // PROTOCOL_DECODE_STORE_H
