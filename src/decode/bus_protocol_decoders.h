#ifndef BUS_PROTOCOL_DECODERS_H
#define BUS_PROTOCOL_DECODERS_H

#include "protocol_decode_store.h"
#include "spi_decoder.h"

#include <QByteArray>
#include <QMetaType>
#include <QString>
#include <QVector>
#include <memory>

// ============================================================================
// 通用总线解码结果结构（统一服务 I²C / CAN 2.0A&B / ARINC 429 / MIL-STD-1553B）
// ============================================================================

enum class BusOverlayRole : int {
    Control = 0, // S / Sr / P / SOF / SYNC / EOF
    Address = 1, // I2C Addr / CAN ID / A429 Label / 1553 Cmd-Sts
    Data    = 2, // Payload
    Meta    = 3, // DLC / SDI / SSM / CRC / Parity / ACK
    Error   = 4  // NACK / CRC Err / Stuff Err / Parity Err / Manchester Err
};

struct BusOverlaySpan {
    double startTimeMs = 0.0;
    double endTimeMs = 0.0;
    QString text;
    BusOverlayRole role = BusOverlayRole::Data;
};

struct BusDecodedFrame {
    int index = 0;
    quint64 startSample = 0;
    quint64 endSample = 0;
    double startTimeMs = 0.0;
    double endTimeMs = 0.0;

    QString typeTag;          // e.g. "I2C WR", "CAN EXT", "A429", "1553 CMD"
    QString idText;           // e.g. "0x50 W", "0x123", "L203", "RT5 T=1 SA=2"
    QString dataText;         // e.g. "A5 3C", "11 22 33 44", "0x12345", "0xBEEF"
    QString detailText;       // 完整字段解释
    QString statusText;       // "OK" 或错误描述
    QString overlayShortText; // 波形总线轨简短标签
    bool hasError = false;

    // 结构化核心字段（便于自动化单测与统计检索）
    quint32 primaryId = 0;
    bool isExtended = false;  // I2C 10-bit / CAN 29-bit
    bool isReadOrRtr = false; // I2C Read / CAN RTR / 1553 T=1
    QVector<quint32> payloadValues;
    QVector<BusOverlaySpan> spans;
};

struct BusDecodeResult {
    bool valid = false;
    bool overviewTooCoarse = false;
    bool partial = false;
    bool fromDiskCache = false;
    ProtocolBusKind bus = ProtocolBusKind::I2c;
    double sampleRate = 0.0;
    QString summaryNote;
    QVector<BusDecodedFrame> frames;
    std::shared_ptr<const BusDecodeStore> store;

    int totalErrorFrames() const
    {
        if (store)
            return int(qMin<quint64>(store->errorFrameCount(), 0x7FFFFFFFULL));
        int n = 0;
        for (const auto &f : frames) {
            if (f.hasError) ++n;
        }
        return n;
    }
    bool isPaged() const { return store != nullptr; }
    quint64 frameCount() const { return store ? store->frameCount() : quint64(frames.size()); }
    quint64 totalErrorFrameCount() const { return store ? store->errorFrameCount() : quint64(totalErrorFrames()); }
    bool hasAnyFrames() const { return frameCount() > 0; }
    BusDecodedFrame frameAt(quint64 idx) const;
    quint64 lowerBoundFrameByTime(double timeMs) const;
};
Q_DECLARE_METATYPE(BusDecodeResult)

// ============================================================================
// 4 种总线协议配置结构
// ============================================================================

struct I2cDecoderConfig {
    bool enabled = false;
    int sclCh = 0;
    int sdaCh = 1;
    double sclThreshV = 1.65;
    double sdaThreshV = 1.65;
    double hysteresisV = 0.20;
    bool includeRwInAddress = false;
    SerialDisplayRadix radix = SerialDisplayRadix::Hex;
    bool showBusOverlay = true;
    bool showThresholdLine = false;

    bool isValid(int maxCh = 32) const
    {
        return sclCh >= 0 && sclCh < maxCh && sdaCh >= 0 && sdaCh < maxCh && sclCh != sdaCh;
    }
    quint32 requiredChannelMask() const
    {
        quint32 m = 0;
        if (sclCh >= 0 && sclCh < 32) m |= (1u << sclCh);
        if (sdaCh >= 0 && sdaCh < 32) m |= (1u << sdaCh);
        return m;
    }
};
Q_DECLARE_METATYPE(I2cDecoderConfig)

struct CanDecoderConfig {
    bool enabled = false;
    bool differential = false;
    int chA = 0; // CAN_H 或单端 CAN_RX
    int chB = 1; // CAN_L（仅 differential 时使用）
    int bitrate = 500000;
    double samplePointPct = 75.0; // 50..90%
    double thresholdV = 1.50;
    double hysteresisV = 0.20;
    bool invertLogic = false; // true = 高电平为显性(0)（例如 CAN_H-CAN_L 差分时显性约 +2V）
    bool enableDbc = false;
    QString dbcFilePath;
    SerialDisplayRadix radix = SerialDisplayRadix::Hex;
    bool showBusOverlay = true;
    bool showThresholdLine = false;

    bool isValid(int maxCh = 32) const
    {
        if (chA < 0 || chA >= maxCh || bitrate <= 0) return false;
        if (differential && (chB < 0 || chB >= maxCh || chB == chA)) return false;
        return true;
    }
    quint32 requiredChannelMask() const
    {
        quint32 m = 0;
        if (chA >= 0 && chA < 32) m |= (1u << chA);
        if (differential && chB >= 0 && chB < 32) m |= (1u << chB);
        return m;
    }
};
Q_DECLARE_METATYPE(CanDecoderConfig)

struct Arinc429DecoderConfig {
    bool enabled = false;
    bool differential = true;
    int chA = 0; // A(+)
    int chB = 1; // B(-)
    int bitrate = 100000; // 100000 (高速) 或 12500 (低速)
    double highThreshV = 3.0;
    double lowThreshV = -3.0;
    double hysteresisV = 0.5;
    bool oddParity = true;
    bool decodeEngineeringUnits = true;
    SerialDisplayRadix radix = SerialDisplayRadix::Hex;
    bool showBusOverlay = true;
    bool showThresholdLine = false;

    bool isValid(int maxCh = 32) const
    {
        if (chA < 0 || chA >= maxCh || bitrate <= 0) return false;
        if (differential && (chB < 0 || chB >= maxCh || chB == chA)) return false;
        return highThreshV > lowThreshV;
    }
    quint32 requiredChannelMask() const
    {
        quint32 m = 0;
        if (chA >= 0 && chA < 32) m |= (1u << chA);
        if (differential && chB >= 0 && chB < 32) m |= (1u << chB);
        return m;
    }
};
Q_DECLARE_METATYPE(Arinc429DecoderConfig)

struct Mil1553DecoderConfig {
    bool enabled = false;
    bool differential = true;
    int chA = 0; // Bus(+)
    int chB = 1; // Bus(-)
    int bitrate = 1000000; // 1 Mbps 标准
    double highThreshV = 2.0;
    double lowThreshV = -2.0;
    double hysteresisV = 0.3;
    bool checkTransactionRules = true;
    SerialDisplayRadix radix = SerialDisplayRadix::Hex;
    bool showBusOverlay = true;
    bool showThresholdLine = false;

    bool isValid(int maxCh = 32) const
    {
        if (chA < 0 || chA >= maxCh || bitrate <= 0) return false;
        if (differential && (chB < 0 || chB >= maxCh || chB == chA)) return false;
        return highThreshV > lowThreshV;
    }
    quint32 requiredChannelMask() const
    {
        quint32 m = 0;
        if (chA >= 0 && chA < 32) m |= (1u << chA);
        if (differential && chB >= 0 && chB < 32) m |= (1u << chB);
        return m;
    }
};
Q_DECLARE_METATYPE(Mil1553DecoderConfig)

struct GenericBusFullConfig {
    ProtocolBusKind bus = ProtocolBusKind::I2c;
    I2cDecoderConfig i2c;
    CanDecoderConfig can;
    Arinc429DecoderConfig a429;
    Mil1553DecoderConfig m1553;

    bool isValid(int maxCh = 32) const
    {
        switch (bus) {
        case ProtocolBusKind::I2c:      return i2c.isValid(maxCh);
        case ProtocolBusKind::Can:      return can.isValid(maxCh);
        case ProtocolBusKind::Arinc429: return a429.isValid(maxCh);
        case ProtocolBusKind::Mil1553:  return m1553.isValid(maxCh);
        default:                        return false;
        }
    }
    quint32 requiredChannelMask() const
    {
        switch (bus) {
        case ProtocolBusKind::I2c:      return i2c.requiredChannelMask();
        case ProtocolBusKind::Can:      return can.requiredChannelMask();
        case ProtocolBusKind::Arinc429: return a429.requiredChannelMask();
        case ProtocolBusKind::Mil1553:  return m1553.requiredChannelMask();
        default:                        return 0u;
        }
    }
    int primaryChannel() const
    {
        switch (bus) {
        case ProtocolBusKind::I2c:      return i2c.sclCh;
        case ProtocolBusKind::Can:      return can.chA;
        case ProtocolBusKind::Arinc429: return a429.chA;
        case ProtocolBusKind::Mil1553:  return m1553.chA;
        default:                        return 0;
        }
    }
    int secondaryChannel() const
    {
        switch (bus) {
        case ProtocolBusKind::I2c:      return i2c.sdaCh;
        case ProtocolBusKind::Can:      return can.differential ? can.chB : -1;
        case ProtocolBusKind::Arinc429: return a429.differential ? a429.chB : -1;
        case ProtocolBusKind::Mil1553:  return m1553.differential ? m1553.chB : -1;
        default:                        return -1;
        }
    }
    SerialDisplayRadix radix() const
    {
        switch (bus) {
        case ProtocolBusKind::I2c:      return i2c.radix;
        case ProtocolBusKind::Can:      return can.radix;
        case ProtocolBusKind::Arinc429: return a429.radix;
        case ProtocolBusKind::Mil1553:  return m1553.radix;
        default:                        return SerialDisplayRadix::Hex;
        }
    }
    quint32 formatFlags() const
    {
        switch (bus) {
        case ProtocolBusKind::I2c:      return i2c.includeRwInAddress ? 1u : 0u;
        case ProtocolBusKind::Can:      return can.enableDbc ? 1u : 0u;
        case ProtocolBusKind::Arinc429: return a429.decodeEngineeringUnits ? 1u : 0u;
        case ProtocolBusKind::Mil1553:  return m1553.checkTransactionRules ? 1u : 0u;
        default:                        return 0u;
        }
    }
};
Q_DECLARE_METATYPE(GenericBusFullConfig)

// ============================================================================
// 解码器与波形合成测试接口
// ============================================================================

namespace BusProtocolDecoders {

QString busDisplayName(ProtocolBusKind bus);

// ---- 1. I²C ----
struct I2cSynthTx {
    quint16 address = 0x50;
    bool is10Bit = false;
    bool isRead = false;
    QVector<quint8> data;
    bool nackAddress = false;
    int nackDataIndex = -1; // >=0 时在该数据字节回 NACK
    bool repeatedStartAfter = false;
};

BusDecodeResult decodeI2c(const I2cDecoderConfig &cfg,
                          double sampleRate,
                          double baseTimeMs,
                          const QVector<double> &sclPhys,
                          const QVector<double> &sdaPhys);

void synthesizeI2cWaveform(const QVector<I2cSynthTx> &txs,
                           double sclHz,
                           double sampleRate,
                           QVector<double> &outScl,
                           QVector<double> &outSda,
                           double highV = 3.3,
                           double lowV = 0.0);

// ---- 2. CAN 2.0A / 2.0B & DBC 物理信号解包 ----
struct CanDbcSignal {
    QString name;
    int startBit = 0;
    int bitLength = 8;
    bool littleEndian = true; // @1 = Intel LE, @0 = Motorola BE
    bool isSigned = false;    // - = signed, + = unsigned
    double factor = 1.0;
    double offset = 0.0;
    QString unit;
};

struct CanDbcMessage {
    quint32 canId = 0;
    bool isExtended = false;
    int dlc = 8;
    QString name;
    QVector<CanDbcSignal> signalsList;
};

class CanDbcDatabase {
public:
    bool parseDbcText(const QString &dbcContent, QString *errOut = nullptr);
    bool loadFromFile(const QString &filePath, QString *errOut = nullptr);
    void clear() { m_messages.clear(); }
    bool isEmpty() const { return m_messages.isEmpty(); }
    int messageCount() const { return m_messages.size(); }
    int totalSignalCount() const;
    const CanDbcMessage *findMessage(quint32 canId, bool isExtended) const;
    QString unpackFrameSignals(quint32 canId,
                               bool isExtended,
                               const QVector<quint32> &payloadBytes,
                               QString *outMsgName = nullptr) const;
private:
    QVector<CanDbcMessage> m_messages;
};

QString formatArinc429Engineering(quint8 labelOctal, quint32 data19, quint8 ssm);

struct CanSynthFrame {
    quint32 id = 0x123;
    bool extended = false;
    bool rtr = false;
    quint8 dlc = 0; // 若 rtr=false 且 data 非空则自动取 data.size()
    QVector<quint8> data;
    bool ack = true;
    bool corruptCrc = false;
    bool injectStuffError = false;
};

quint16 computeCanCrc15(const QVector<quint8> &destuffedBits);

BusDecodeResult decodeCan(const CanDecoderConfig &cfg,
                          double sampleRate,
                          double baseTimeMs,
                          const QVector<double> &chAPhys,
                          const QVector<double> &chBPhys = {});

void synthesizeCanWaveform(const QVector<CanSynthFrame> &frames,
                           int bitrate,
                           double sampleRate,
                           bool differential,
                           QVector<double> &outChA,
                           QVector<double> &outChB);

// ---- 3. ARINC 429 ----
struct Arinc429WordSpec {
    quint8 labelOctal = 0203; // 标准八进制 Label (0..255，总线按 bit8..bit1 反序发送)
    quint8 sdi = 0;           // 2-bit (0..3)
    quint32 data = 0;         // 19-bit (0..0x7FFFF)
    quint8 ssm = 3;           // 2-bit (0..3)
    bool oddParity = true;
    bool corruptParity = false;
};

quint32 encodeArinc429Word(const Arinc429WordSpec &spec);

BusDecodeResult decodeArinc429(const Arinc429DecoderConfig &cfg,
                               double sampleRate,
                               double baseTimeMs,
                               const QVector<double> &chAPhys,
                               const QVector<double> &chBPhys = {});

void synthesizeArinc429Waveform(const QVector<Arinc429WordSpec> &words,
                                int bitrate,
                                double sampleRate,
                                bool differential,
                                QVector<double> &outChA,
                                QVector<double> &outChB);

// ---- 4. MIL-STD-1553B ----
enum class Mil1553WordKind : int {
    Command = 0,
    Data    = 1,
    Status  = 2
};

struct Mil1553WordSpec {
    Mil1553WordKind kind = Mil1553WordKind::Command;
    quint16 payload16 = 0; // 16-bit 数据域（Command: RT[15:11] TR[10] SA[9:5] WC[4:0]）
    bool corruptParity = false;
    bool injectManchesterError = false;
    double gapAfterUs = 0.0; // 字后空闲间隔（0 = 紧邻连续字，>4us = 响应/消息间隔）
};

quint16 packMil1553Command(quint8 rtAddr, bool transmit, quint8 subAddr, quint8 wordCount);

BusDecodeResult decodeMil1553(const Mil1553DecoderConfig &cfg,
                              double sampleRate,
                              double baseTimeMs,
                              const QVector<double> &chAPhys,
                              const QVector<double> &chBPhys = {});

void synthesizeMil1553Waveform(const QVector<Mil1553WordSpec> &words,
                               int bitrate,
                               double sampleRate,
                               bool differential,
                               QVector<double> &outChA,
                               QVector<double> &outChB);

// Raw16 通道换算直通辅助（供 ProtocolDecodeController 复用）
QVector<double> rawToPhys(const SerialDecoder::RawChannelInput &in);

// 紧凑 32B 外存记录双向无损打包与按需格式化（供百 GB 全记录流式解码与 .wddec 秒开复用）
CompactBusFrame packBusFrameToCompact(ProtocolBusKind bus, const BusDecodedFrame &f);
BusDecodedFrame unpackCompactBusFrame(const CompactBusFrame &cf,
                                      quint64 index,
                                      double sampleRate,
                                      double baseTimeMs,
                                      SerialDisplayRadix radix,
                                      quint32 formatFlags = 1u,
                                      const QString &dbcPath = QString());

} // namespace BusProtocolDecoders

#endif // BUS_PROTOCOL_DECODERS_H
