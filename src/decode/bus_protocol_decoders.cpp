#include "bus_protocol_decoders.h"

#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QtGlobal>
#include <algorithm>
#include <cmath>

namespace {

inline double sampleToMs(quint64 sampleIdx, double sampleRate, double baseTimeMs)
{
    return baseTimeMs + (sampleRate > 0.0 ? double(sampleIdx) * 1000.0 / sampleRate : 0.0);
}

QVector<quint8> digitizeSchmitt(const QVector<double> &sig, double threshV, double hystV, bool invert)
{
    const int n = sig.size();
    QVector<quint8> out(n);
    if (n == 0) return out;
    const double halfH = qMax(0.0, hystV * 0.5);
    const double vHi = threshV + halfH;
    const double vLo = threshV - halfH;
    int st = (sig.at(0) >= threshV) ? 1 : 0;
    for (int i = 0; i < n; ++i) {
        const double v = sig.at(i);
        if (st == 0) {
            if (v >= vHi) st = 1;
        } else {
            if (v <= vLo) st = 0;
        }
        out[i] = quint8(invert ? (1 - st) : st);
    }
    return out;
}

QVector<qint8> digitizeTriState(const QVector<double> &sig, double highThreshV, double lowThreshV, double hystV)
{
    const int n = sig.size();
    QVector<qint8> out(n);
    if (n == 0) return out;
    const double h = qMax(0.0, qMin(hystV, (highThreshV - lowThreshV) * 0.25));
    const double hiEnter = highThreshV;
    const double hiLeave = highThreshV - h;
    const double loEnter = lowThreshV;
    const double loLeave = lowThreshV + h;

    qint8 st = 0;
    if (sig.at(0) >= hiEnter) st = 1;
    else if (sig.at(0) <= loEnter) st = -1;

    for (int i = 0; i < n; ++i) {
        const double v = sig.at(i);
        if (st == 0) {
            if (v >= hiEnter) st = 1;
            else if (v <= loEnter) st = -1;
        } else if (st > 0) {
            if (v <= loEnter) st = -1;
            else if (v <= hiLeave) st = 0;
        } else {
            if (v >= hiEnter) st = 1;
            else if (v >= loLeave) st = 0;
        }
        out[i] = st;
    }
    return out;
}

QVector<double> buildEffectiveSignal(const QVector<double> &chA, const QVector<double> &chB, bool differential)
{
    if (!differential) return chA;
    const int n = qMin(chA.size(), chB.size());
    QVector<double> diff(n);
    for (int i = 0; i < n; ++i) diff[i] = chA.at(i) - chB.at(i);
    return diff;
}

QString hexPrefixed(quint32 val, int digits)
{
    return QStringLiteral("0x") + QStringLiteral("%1").arg(val, digits, 16, QLatin1Char('0')).toUpper();
}

QString formatByteWithRadix(quint8 b, SerialDisplayRadix radix)
{
    switch (radix) {
    case SerialDisplayRadix::Ascii:
        if (b >= 0x20 && b <= 0x7E) return QString(QChar::fromLatin1(char(b)));
        return hexPrefixed(b, 2);
    case SerialDisplayRadix::Dec:
        return QString::number(b);
    case SerialDisplayRadix::Bin:
        return QStringLiteral("%1").arg(b, 8, 2, QLatin1Char('0'));
    case SerialDisplayRadix::Hex:
    default:
        return QStringLiteral("%1").arg(b, 2, 16, QLatin1Char('0')).toUpper();
    }
}

QString formatUintWithRadix(quint32 val, int bits, SerialDisplayRadix radix)
{
    switch (radix) {
    case SerialDisplayRadix::Dec:
        return QString::number(val);
    case SerialDisplayRadix::Bin:
        return QStringLiteral("%1").arg(val, bits, 2, QLatin1Char('0'));
    case SerialDisplayRadix::Ascii:
    case SerialDisplayRadix::Hex:
    default: {
        const int digits = qBound(1, (bits + 3) / 4, 8);
        return hexPrefixed(val, digits);
    }
    }
}

struct TriRun {
    qint8 state = 0;
    int start = 0;
    int end = 0; // exclusive
    int length() const { return end - start; }
};

QVector<TriRun> buildTriRuns(const QVector<qint8> &tri, int minGlitchSamples)
{
    QVector<TriRun> runs;
    const int n = tri.size();
    if (n == 0) return runs;
    int i = 0;
    while (i < n) {
        const qint8 s = tri.at(i);
        int j = i + 1;
        while (j < n && tri.at(j) == s) ++j;
        if (!runs.isEmpty() && (j - i) < minGlitchSamples && j < n && tri.at(j) == runs.last().state) {
            // 吸收单样点尖峰毛刺
            runs.last().end = j;
        } else if (!runs.isEmpty() && runs.last().state == s) {
            runs.last().end = j;
        } else {
            runs.append(TriRun{s, i, j});
        }
        i = j;
    }
    return runs;
}

} // namespace

namespace BusProtocolDecoders {

QString busDisplayName(ProtocolBusKind bus)
{
    switch (bus) {
    case ProtocolBusKind::Serial:   return QStringLiteral("串口");
    case ProtocolBusKind::Spi:      return QStringLiteral("SPI");
    case ProtocolBusKind::I2c:      return QStringLiteral("I²C");
    case ProtocolBusKind::Can:      return QStringLiteral("CAN");
    case ProtocolBusKind::Arinc429: return QStringLiteral("ARINC 429");
    case ProtocolBusKind::Mil1553:  return QStringLiteral("MIL-STD-1553B");
    }
    return QStringLiteral("协议");
}

QVector<double> rawToPhys(const SerialDecoder::RawChannelInput &in)
{
    const int n = in.effectiveCount();
    if (n <= 0 || in.samples.isEmpty()) return {};
    return ScopeDsp::conditionSamples(in.samples.constData(), n, in.cparams);
}

// ============================================================================
// 1. I²C 解码器（START / ReSTART / STOP / 7-bit & 10-bit Addr / R/W / ACK & NACK）
// ============================================================================

BusDecodeResult decodeI2c(const I2cDecoderConfig &cfg,
                          double sampleRate,
                          double baseTimeMs,
                          const QVector<double> &sclPhys,
                          const QVector<double> &sdaPhys)
{
    BusDecodeResult res;
    res.bus = ProtocolBusKind::I2c;
    res.sampleRate = sampleRate;
    const int n = qMin(sclPhys.size(), sdaPhys.size());
    if (n < 4 || sampleRate <= 0.0) {
        res.summaryNote = QStringLiteral("等待 I²C 采样数据");
        return res;
    }
    res.valid = true;

    const QVector<quint8> scl = digitizeSchmitt(sclPhys, cfg.sclThreshV, cfg.hysteresisV, false);
    const QVector<quint8> sda = digitizeSchmitt(sdaPhys, cfg.sdaThreshV, cfg.hysteresisV, false);

    struct RawByte {
        quint8 value = 0;
        bool ack = false;
        int bitCount = 0;
        quint64 startSample = 0;
        quint64 endSample = 0;
        quint64 ackStart = 0;
        quint64 ackEnd = 0;
    };

    bool inTx = false;
    bool isReStart = false;
    quint64 txStartSample = 0;
    QVector<RawByte> txBytes;
    bool curByteActive = false;
    bool curByteHadFall = false;
    RawByte curByte{};
    quint16 last10BitAddr = 0;
    bool hasLast10Bit = false;

    auto finalizeTx = [&](quint64 endSample, bool endedByStop) {
        if (!inTx) return;
        // 丢弃 STOP/ReSTART 建立前的单次 SCL 拉高沿（该沿未完成完整比特时钟下降）
        if (curByteActive && (curByte.bitCount >= 2 || (curByte.bitCount == 1 && curByteHadFall))) {
            curByte.endSample = endSample;
            txBytes.append(curByte);
        }
        curByteActive = false;
        curByteHadFall = false;
        if (txBytes.isEmpty()) {
            inTx = false;
            return;
        }

        BusDecodedFrame f;
        f.index = res.frames.size();
        f.startSample = txStartSample;
        f.endSample = qMax(txStartSample + 1, endSample);
        f.startTimeMs = sampleToMs(f.startSample, sampleRate, baseTimeMs);
        f.endTimeMs = sampleToMs(f.endSample, sampleRate, baseTimeMs);

        const double startSpanEnd = sampleToMs(
            qMin(f.endSample, txBytes.first().startSample), sampleRate, baseTimeMs);
        f.spans.append(BusOverlaySpan{
            f.startTimeMs,
            qMax(f.startTimeMs, startSpanEnd),
            isReStart ? QStringLiteral("Sr") : QStringLiteral("S"),
            BusOverlayRole::Control
        });

        const RawByte &b0 = txBytes.at(0);
        const bool completeAddr0 = (b0.bitCount == 9);
        const bool is10BitPrefix = ((b0.value & 0xF8u) == 0xF0u);
        bool isRead = (b0.value & 0x01u) != 0u;
        int dataStartIdx = 1;
        quint16 addr = (b0.value >> 1) & 0x7Fu;
        bool is10Bit = false;

        if (is10BitPrefix) {
            is10Bit = true;
            const quint16 hi2 = quint16((b0.value >> 1) & 0x03u);
            if (!isRead && txBytes.size() >= 2 && txBytes.at(1).bitCount >= 8) {
                addr = quint16((hi2 << 8) | txBytes.at(1).value);
                last10BitAddr = addr;
                hasLast10Bit = true;
                dataStartIdx = 2;
            } else if (isRead && hasLast10Bit) {
                addr = quint16((hi2 << 8) | (last10BitAddr & 0xFFu));
                dataStartIdx = 1;
            } else {
                addr = quint16(hi2 << 8);
                dataStartIdx = 1;
            }
        }

        f.primaryId = addr;
        f.isExtended = is10Bit;
        f.isReadOrRtr = isRead;
        f.typeTag = isRead ? QStringLiteral("I2C RD") : QStringLiteral("I2C WR");

        QString addrDisplay;
        if (is10Bit) {
            addrDisplay = QStringLiteral("%1(10b) %2")
                .arg(hexPrefixed(addr, 3), isRead ? QStringLiteral("R") : QStringLiteral("W"));
        } else if (cfg.includeRwInAddress) {
            addrDisplay = QStringLiteral("%1 %2")
                .arg(hexPrefixed(b0.value, 2), isRead ? QStringLiteral("R") : QStringLiteral("W"));
        } else {
            addrDisplay = QStringLiteral("%1 %2")
                .arg(hexPrefixed(addr, 2), isRead ? QStringLiteral("R") : QStringLiteral("W"));
        }
        f.idText = addrDisplay;

        QStringList errList;
        if (!completeAddr0) {
            errList << QStringLiteral("地址位残缺(%1b)").arg(b0.bitCount);
        } else if (!b0.ack) {
            errList << QStringLiteral("地址NACK");
        }

        // 地址字节 span
        f.spans.append(BusOverlaySpan{
            sampleToMs(b0.startSample, sampleRate, baseTimeMs),
            sampleToMs(b0.ackStart > b0.startSample ? b0.ackStart : b0.endSample, sampleRate, baseTimeMs),
            addrDisplay,
            BusOverlayRole::Address
        });
        if (completeAddr0) {
            f.spans.append(BusOverlaySpan{
                sampleToMs(b0.ackStart, sampleRate, baseTimeMs),
                sampleToMs(b0.ackEnd, sampleRate, baseTimeMs),
                b0.ack ? QStringLiteral("A") : QStringLiteral("N"),
                b0.ack ? BusOverlayRole::Meta : BusOverlayRole::Error
            });
        }
        if (dataStartIdx == 2) {
            const RawByte &b1 = txBytes.at(1);
            f.spans.append(BusOverlaySpan{
                sampleToMs(b1.startSample, sampleRate, baseTimeMs),
                sampleToMs(b1.ackStart > b1.startSample ? b1.ackStart : b1.endSample, sampleRate, baseTimeMs),
                QStringLiteral("A2:%1").arg(hexPrefixed(b1.value, 2)),
                BusOverlayRole::Address
            });
            if (b1.bitCount == 9) {
                if (!b1.ack) errList << QStringLiteral("10b低字节NACK");
                f.spans.append(BusOverlaySpan{
                    sampleToMs(b1.ackStart, sampleRate, baseTimeMs),
                    sampleToMs(b1.ackEnd, sampleRate, baseTimeMs),
                    b1.ack ? QStringLiteral("A") : QStringLiteral("N"),
                    b1.ack ? BusOverlayRole::Meta : BusOverlayRole::Error
                });
            } else {
                errList << QStringLiteral("10b低字节残缺");
            }
        }

        QStringList dataTokens;
        QStringList detailParts;
        detailParts << (isReStart ? QStringLiteral("ReSTART") : QStringLiteral("START"))
                    << QStringLiteral("Addr=%1 [%2]").arg(addrDisplay, completeAddr0 ? (b0.ack ? QStringLiteral("ACK") : QStringLiteral("NACK")) : QStringLiteral("INC"));

        for (int bi = dataStartIdx; bi < txBytes.size(); ++bi) {
            const RawByte &db = txBytes.at(bi);
            const bool isLast = (bi == txBytes.size() - 1);
            if (db.bitCount < 8) {
                errList << QStringLiteral("D%1残缺(%2b)").arg(bi - dataStartIdx).arg(db.bitCount);
                continue;
            }
            f.payloadValues.append(db.value);
            const QString tok = formatByteWithRadix(db.value, cfg.radix);
            dataTokens << tok;
            const bool hasAckBit = (db.bitCount == 9);
            const bool nackIsErr = hasAckBit && !db.ack && !(isRead && isLast);
            if (nackIsErr) {
                errList << QStringLiteral("D%1 NACK").arg(bi - dataStartIdx);
            } else if (!hasAckBit) {
                errList << QStringLiteral("D%1缺ACK位").arg(bi - dataStartIdx);
            }
            detailParts << QStringLiteral("%1[%2]")
                .arg(tok, hasAckBit ? (db.ack ? QStringLiteral("A") : QStringLiteral("N")) : QStringLiteral("?"));

            f.spans.append(BusOverlaySpan{
                sampleToMs(db.startSample, sampleRate, baseTimeMs),
                sampleToMs(db.ackStart > db.startSample ? db.ackStart : db.endSample, sampleRate, baseTimeMs),
                tok,
                BusOverlayRole::Data
            });
            if (hasAckBit) {
                f.spans.append(BusOverlaySpan{
                    sampleToMs(db.ackStart, sampleRate, baseTimeMs),
                    sampleToMs(db.ackEnd, sampleRate, baseTimeMs),
                    db.ack ? QStringLiteral("A") : QStringLiteral("N"),
                    nackIsErr ? BusOverlayRole::Error : BusOverlayRole::Meta
                });
            }
        }

        if (endedByStop) {
            detailParts << QStringLiteral("STOP");
            const double stopStartMs = sampleToMs(
                txBytes.last().endSample < f.endSample ? txBytes.last().endSample : f.endSample,
                sampleRate, baseTimeMs);
            f.spans.append(BusOverlaySpan{stopStartMs, f.endTimeMs, QStringLiteral("P"), BusOverlayRole::Control});
        }

        f.dataText = dataTokens.isEmpty() ? QStringLiteral("-") : dataTokens.join(QLatin1Char(' '));
        f.detailText = detailParts.join(QStringLiteral(" | "));
        f.hasError = !errList.isEmpty();
        f.statusText = f.hasError ? errList.join(QStringLiteral("; ")) : QStringLiteral("OK");
        f.overlayShortText = dataTokens.isEmpty()
            ? addrDisplay
            : QStringLiteral("%1: %2").arg(addrDisplay, dataTokens.mid(0, 4).join(QLatin1Char(' ')));
        if (dataTokens.size() > 4) f.overlayShortText += QStringLiteral("…");

        res.frames.append(f);
        txBytes.clear();
        inTx = false;
    };

    for (int i = 1; i < n; ++i) {
        const quint8 sclPrev = scl.at(i - 1);
        const quint8 sclCur  = scl.at(i);
        const quint8 sdaPrev = sda.at(i - 1);
        const quint8 sdaCur  = sda.at(i);

        // START / ReSTART: SCL 高电平时 SDA 下降沿
        if (sclPrev == 1 && sclCur == 1 && sdaPrev == 1 && sdaCur == 0) {
            const bool wasInTx = inTx;
            if (wasInTx) finalizeTx(quint64(i), false);
            inTx = true;
            isReStart = wasInTx;
            txStartSample = quint64(i);
            txBytes.clear();
            curByteActive = false;
            curByteHadFall = false;
            curByte = RawByte{};
            continue;
        }
        // STOP: SCL 高电平时 SDA 上升沿
        if (sclPrev == 1 && sclCur == 1 && sdaPrev == 0 && sdaCur == 1) {
            if (inTx) finalizeTx(quint64(i), true);
            continue;
        }
        // SCL 下降沿：标记当前字节已有完整时钟脉冲
        if (inTx && curByteActive && sclPrev == 1 && sclCur == 0) {
            curByteHadFall = true;
        }
        // SCL 上升沿采样 SDA
        if (inTx && sclPrev == 0 && sclCur == 1) {
            if (!curByteActive) {
                curByteActive = true;
                curByteHadFall = false;
                curByte = RawByte{};
                curByte.startSample = quint64(i);
            }
            if (curByte.bitCount < 8) {
                curByte.value = quint8((curByte.value << 1) | (sdaCur & 1u));
                curByte.bitCount++;
                curByte.endSample = quint64(i);
            } else {
                curByte.ack = (sdaCur == 0);
                curByte.bitCount = 9;
                curByte.ackStart = curByte.endSample;
                curByte.ackEnd = quint64(i);
                curByte.endSample = quint64(i);
                txBytes.append(curByte);
                curByteActive = false;
                curByteHadFall = false;
                curByte = RawByte{};
            }
        }
    }
    if (inTx) finalizeTx(quint64(n - 1), false);

    res.summaryNote = QStringLiteral("I²C：%1 笔事务，%2 处异常")
        .arg(res.frames.size()).arg(res.totalErrorFrames());
    return res;
}

void synthesizeI2cWaveform(const QVector<I2cSynthTx> &txs,
                           double sclHz,
                           double sampleRate,
                           QVector<double> &outScl,
                           QVector<double> &outSda,
                           double highV,
                           double lowV)
{
    outScl.clear();
    outSda.clear();
    if (sclHz <= 0.0 || sampleRate <= 0.0) return;

    const int qStep = qMax(2, int(std::lround(sampleRate / (sclHz * 4.0))));
    auto push = [&](bool sclHi, bool sdaHi, int count) {
        const double sv = sclHi ? highV : lowV;
        const double dv = sdaHi ? highV : lowV;
        for (int i = 0; i < count; ++i) {
            outScl.append(sv);
            outSda.append(dv);
        }
    };
    auto emitStart = [&](bool repeated) {
        if (repeated) {
            push(false, true, qStep);
            push(true, true, qStep);
        } else {
            push(true, true, qStep * 2);
        }
        push(true, false, qStep);
        push(false, false, qStep);
    };
    auto emitStop = [&]() {
        push(false, false, qStep);
        push(true, false, qStep);
        push(true, true, qStep * 3);
    };
    auto emitByte = [&](quint8 byteVal, bool ack) {
        for (int bit = 7; bit >= 0; --bit) {
            const bool b = ((byteVal >> bit) & 1u) != 0;
            push(false, b, qStep);
            push(true, b, qStep * 2);
            push(false, b, qStep);
        }
        const bool ackSda = !ack; // ACK = SDA low
        push(false, ackSda, qStep);
        push(true, ackSda, qStep * 2);
        push(false, ackSda, qStep);
    };

    push(true, true, qStep * 4);
    bool prevRepeated = false;
    for (int ti = 0; ti < txs.size(); ++ti) {
        const auto &tx = txs.at(ti);
        emitStart(prevRepeated);
        if (tx.is10Bit) {
            const quint8 hdr = quint8(0xF0u | ((tx.address >> 7) & 0x06u) | (tx.isRead ? 1u : 0u));
            emitByte(hdr, !tx.nackAddress);
            if (!tx.nackAddress && !tx.isRead) {
                emitByte(quint8(tx.address & 0xFFu), true);
            }
        } else {
            const quint8 hdr = quint8(((tx.address & 0x7Fu) << 1) | (tx.isRead ? 1u : 0u));
            emitByte(hdr, !tx.nackAddress);
        }
        if (!tx.nackAddress) {
            for (int di = 0; di < tx.data.size(); ++di) {
                const bool isLastRead = tx.isRead && (di == tx.data.size() - 1);
                const bool ack = (tx.nackDataIndex == di) ? false : !isLastRead;
                emitByte(tx.data.at(di), ack);
            }
        }
        if (tx.repeatedStartAfter && ti + 1 < txs.size()) {
            prevRepeated = true;
        } else {
            emitStop();
            prevRepeated = false;
        }
    }
    push(true, true, qStep * 4);
}

// ============================================================================
// 2. CAN 2.0A / 2.0B 解码器与 Vector DBC 信号解包
// ============================================================================

namespace {

struct CachedDbcEntry {
    qint64 mtimeMs = -1;
    qint64 fileSize = -1;
    CanDbcDatabase db;
};

const CanDbcDatabase *loadCachedDbc(const QString &filePath)
{
    if (filePath.trimmed().isEmpty()) return nullptr;
    static QMutex s_dbcMutex;
    static QHash<QString, CachedDbcEntry> s_dbcCache;

    const QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile()) return nullptr;
    const QString clean = fi.absoluteFilePath();
    const qint64 mt = fi.lastModified().toMSecsSinceEpoch();
    const qint64 sz = fi.size();

    QMutexLocker lk(&s_dbcMutex);
    auto it = s_dbcCache.find(clean);
    if (it != s_dbcCache.end() && it->mtimeMs == mt && it->fileSize == sz)
        return it->db.isEmpty() ? nullptr : &it->db;

    CachedDbcEntry entry;
    entry.mtimeMs = mt;
    entry.fileSize = sz;
    if (!entry.db.loadFromFile(clean, nullptr) || entry.db.isEmpty())
        return nullptr;
    auto ins = s_dbcCache.insert(clean, std::move(entry));
    return &ins->db;
}

quint64 extractCanSignalRawBits(const QVector<quint32> &payloadBytes,
                                int startBit,
                                int bitLength,
                                bool littleEndian)
{
    if (bitLength <= 0 || bitLength > 64 || payloadBytes.isEmpty())
        return 0ULL;
    const int totalBits = payloadBytes.size() * 8;
    quint64 raw = 0ULL;
    if (littleEndian) {
        for (int k = 0; k < bitLength; ++k) {
            const int bitPos = startBit + k;
            if (bitPos < 0 || bitPos >= totalBits) continue;
            const quint8 byteVal = quint8(payloadBytes.at(bitPos / 8) & 0xFFu);
            const quint64 b = (byteVal >> (bitPos % 8)) & 1u;
            raw |= (b << k);
        }
    } else {
        int curBit = startBit;
        for (int k = 0; k < bitLength; ++k) {
            quint64 b = 0ULL;
            if (curBit >= 0 && curBit < totalBits) {
                const quint8 byteVal = quint8(payloadBytes.at(curBit / 8) & 0xFFu);
                b = (byteVal >> (curBit % 8)) & 1u;
            }
            raw = (raw << 1) | b;
            if ((curBit % 8) > 0)
                --curBit;
            else
                curBit = (curBit / 8 + 1) * 8 + 7;
        }
    }
    return raw;
}

} // namespace

bool CanDbcDatabase::loadFromFile(const QString &filePath, QString *errOut)
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (errOut) *errOut = QStringLiteral("无法打开 DBC 文件：%1").arg(f.errorString());
        return false;
    }
    const QByteArray raw = f.readAll();
    QString content = QString::fromUtf8(raw);
    if (content.contains(QChar::ReplacementCharacter))
        content = QString::fromLocal8Bit(raw);
    return parseDbcText(content, errOut);
}

bool CanDbcDatabase::parseDbcText(const QString &dbcContent, QString *errOut)
{
    m_messages.clear();
    static const QRegularExpression kBoRe(
        QStringLiteral("^\\s*BO_\\s+(\\d+)\\s+([A-Za-z0-9_]+)\\s*:\\s*(\\d+)"));
    static const QRegularExpression kSgRe(
        QStringLiteral("^\\s*SG_\\s+([A-Za-z0-9_]+)(?:\\s+[mM]\\d*)?\\s*:\\s*(\\d+)\\|(\\d+)@([01])([+-])\\s*\\(\\s*([^,]+)\\s*,\\s*([^\\)]+)\\s*\\)\\s*\\[[^\\]]*\\]\\s*\"([^\"]*)\""));

    const QStringList lines = dbcContent.split(QLatin1Char('\n'));
    int activeMsgIdx = -1;
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty()) continue;

        const QRegularExpressionMatch boMatch = kBoRe.match(line);
        if (boMatch.hasMatch()) {
            bool okId = false;
            const quint32 rawId = boMatch.captured(1).toUInt(&okId);
            if (!okId) { activeMsgIdx = -1; continue; }
            CanDbcMessage msg;
            msg.isExtended = (rawId & 0x80000000u) != 0u;
            msg.canId = msg.isExtended ? (rawId & 0x1FFFFFFFu) : (rawId & 0x7FFu);
            msg.name = boMatch.captured(2);
            msg.dlc = boMatch.captured(3).toInt();
            m_messages.append(msg);
            activeMsgIdx = m_messages.size() - 1;
            continue;
        }

        if (activeMsgIdx >= 0 && line.startsWith(QLatin1String("SG_"))) {
            const QRegularExpressionMatch sgMatch = kSgRe.match(line);
            if (sgMatch.hasMatch()) {
                CanDbcSignal sig;
                sig.name = sgMatch.captured(1);
                sig.startBit = sgMatch.captured(2).toInt();
                sig.bitLength = qBound(1, sgMatch.captured(3).toInt(), 64);
                sig.littleEndian = (sgMatch.captured(4) == QLatin1String("1"));
                sig.isSigned = (sgMatch.captured(5) == QLatin1String("-"));
                bool okF = false, okO = false;
                sig.factor = sgMatch.captured(6).trimmed().toDouble(&okF);
                sig.offset = sgMatch.captured(7).trimmed().toDouble(&okO);
                if (!okF) sig.factor = 1.0;
                if (!okO) sig.offset = 0.0;
                sig.unit = sgMatch.captured(8).trimmed();
                m_messages[activeMsgIdx].signalsList.append(sig);
            }
            continue;
        }

        if (!rawLine.startsWith(QLatin1Char(' ')) && !rawLine.startsWith(QLatin1Char('\t'))) {
            activeMsgIdx = -1;
        }
    }

    if (m_messages.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("未在 DBC 文件中解析到任何有效 BO_ 报文定义");
        return false;
    }
    return true;
}

int CanDbcDatabase::totalSignalCount() const
{
    int n = 0;
    for (const auto &m : m_messages) n += m.signalsList.size();
    return n;
}

const CanDbcMessage *CanDbcDatabase::findMessage(quint32 canId, bool isExtended) const
{
    for (int i = 0; i < m_messages.size(); ++i) {
        const auto &m = m_messages.at(i);
        if (m.canId == canId && m.isExtended == isExtended)
            return &m;
    }
    return nullptr;
}

QString CanDbcDatabase::unpackFrameSignals(quint32 canId,
                                           bool isExtended,
                                           const QVector<quint32> &payloadBytes,
                                           QString *outMsgName) const
{
    const CanDbcMessage *msg = findMessage(canId, isExtended);
    if (!msg) return {};
    if (outMsgName) *outMsgName = msg->name;
    if (payloadBytes.isEmpty() || msg->signalsList.isEmpty())
        return msg->name;

    QStringList parts;
    for (const auto &sig : msg->signalsList) {
        const quint64 raw = extractCanSignalRawBits(payloadBytes, sig.startBit, sig.bitLength, sig.littleEndian);
        double phys = 0.0;
        if (sig.isSigned && sig.bitLength < 64 && (raw & (1ULL << (sig.bitLength - 1)))) {
            const qint64 sraw = qint64(raw | (~0ULL << sig.bitLength));
            phys = double(sraw) * sig.factor + sig.offset;
        } else if (sig.isSigned && sig.bitLength == 64) {
            phys = double(qint64(raw)) * sig.factor + sig.offset;
        } else {
            phys = double(raw) * sig.factor + sig.offset;
        }
        QString valStr = QString::number(phys, 'g', 6);
        if (!sig.unit.isEmpty())
            valStr += QLatin1Char(' ') + sig.unit;
        parts << QStringLiteral("%1=%2").arg(sig.name, valStr);
    }
    return QStringLiteral("[%1] %2").arg(msg->name, parts.join(QStringLiteral(", ")));
}

quint16 computeCanCrc15(const QVector<quint8> &destuffedBits)
{
    quint16 crc = 0;
    for (quint8 bit : destuffedBits) {
        const quint16 nxt = quint16((bit & 1u) ^ ((crc >> 14) & 1u));
        crc = quint16((crc << 1) & 0x7FFFu);
        if (nxt) crc ^= 0x4599u;
    }
    return quint16(crc & 0x7FFFu);
}

BusDecodeResult decodeCan(const CanDecoderConfig &cfg,
                          double sampleRate,
                          double baseTimeMs,
                          const QVector<double> &chAPhys,
                          const QVector<double> &chBPhys)
{
    BusDecodeResult res;
    res.bus = ProtocolBusKind::Can;
    res.sampleRate = sampleRate;
    const QVector<double> sig = buildEffectiveSignal(chAPhys, chBPhys, cfg.differential);
    const int n = sig.size();
    if (n < 16 || sampleRate <= 0.0 || cfg.bitrate <= 0) {
        res.summaryNote = QStringLiteral("等待 CAN 采样数据");
        return res;
    }
    const double spb = sampleRate / double(cfg.bitrate);
    if (spb < 3.0) {
        res.overviewTooCoarse = true;
        res.summaryNote = QStringLiteral("采样率不足（每比特仅 %1 点，建议 ≥ 4）").arg(spb, 0, 'f', 1);
        return res;
    }
    res.valid = true;

    const CanDbcDatabase *dbcDb = (cfg.enableDbc && !cfg.dbcFilePath.trimmed().isEmpty())
        ? loadCachedDbc(cfg.dbcFilePath)
        : nullptr;

    // 逻辑值：0 = Dominant(显性), 1 = Recessive(隐性)
    const QVector<quint8> logic = digitizeSchmitt(sig, cfg.thresholdV, cfg.hysteresisV, cfg.invertLogic);
    const double sampleFrac = qBound(0.50, cfg.samplePointPct / 100.0, 0.90);

    int pos = 1;
    // 确保至少见过一次隐性空闲
    while (pos < n && logic.at(pos - 1) == 0) ++pos;

    while (pos < n - int(spb * 8.0)) {
        // 寻找 SOF：隐性(1) -> 显性(0) 下降沿
        if (!(logic.at(pos - 1) == 1 && logic.at(pos) == 0)) {
            ++pos;
            continue;
        }

        const int sofSample = pos;
        double bitStart = double(sofSample);
        int bitIdx = 0;

        auto readNextRawBit = [&](quint8 &outBit, double &outStart, double &outEnd) -> bool {
            if (bitIdx > 0) {
                // 隐性->显性跳变重同步（±0.35 bit 窗口内捕获边缘对齐相位）
                const int searchLo = qMax(1, int(std::floor(bitStart - 0.35 * spb)));
                const int searchHi = qMin(n - 1, int(std::ceil(bitStart + 0.35 * spb)));
                for (int k = searchLo; k <= searchHi; ++k) {
                    if (logic.at(k - 1) == 1 && logic.at(k) == 0) {
                        bitStart = double(k);
                        break;
                    }
                }
            }
            const int samplePos = int(std::llround(bitStart + sampleFrac * spb));
            if (samplePos >= n) return false;
            outBit = logic.at(samplePos);
            outStart = bitStart;
            outEnd = bitStart + spb;
            bitStart += spb;
            ++bitIdx;
            return true;
        };

        // 逐 bit 采样并执行 CAN 位填充去除（SOF..CRC 共最多 128 raw bits）
        QVector<quint8> destuffed;
        QVector<double> bitStarts;
        QVector<double> bitEnds;
        destuffed.reserve(128);
        bitStarts.reserve(128);
        bitEnds.reserve(128);

        int sameRun = 0;
        int lastRaw = -1;
        int stuffBitsRemoved = 0;
        bool stuffError = false;
        double stuffErrStart = 0.0, stuffErrEnd = 0.0;

        auto readDestuffedBit = [&](quint8 &outBit, double &bStart, double &bEnd) -> bool {
            for (;;) {
                quint8 raw = 1;
                double rs = 0.0, re = 0.0;
                if (!readNextRawBit(raw, rs, re)) return false;
                if (sameRun == 5) {
                    if (int(raw) == lastRaw) {
                        stuffError = true;
                        stuffErrStart = rs;
                        stuffErrEnd = re;
                        return false;
                    }
                    // 正常填充位：丢弃，并作为新游程第 1 位
                    ++stuffBitsRemoved;
                    sameRun = 1;
                    lastRaw = int(raw);
                    continue;
                }
                if (int(raw) == lastRaw) {
                    ++sameRun;
                } else {
                    sameRun = 1;
                    lastRaw = int(raw);
                }
                outBit = raw;
                bStart = rs;
                bEnd = re;
                return true;
            }
        };

        auto pullBits = [&](int count) -> bool {
            for (int k = 0; k < count; ++k) {
                quint8 b = 0;
                double s = 0.0, e = 0.0;
                if (!readDestuffedBit(b, s, e)) return false;
                destuffed.append(b);
                bitStarts.append(s);
                bitEnds.append(e);
            }
            return true;
        };

        bool ok = pullBits(14); // SOF(1) + BaseID(11) + RTR/SRR(1) + IDE(1)
        if (!ok && stuffError) {
            // 错误帧（例如连续 6 个显性位主动错误标志）
            BusDecodedFrame ef;
            ef.index = res.frames.size();
            ef.startSample = quint64(sofSample);
            ef.endSample = quint64(qMin<double>(n - 1, stuffErrEnd));
            ef.startTimeMs = sampleToMs(ef.startSample, sampleRate, baseTimeMs);
            ef.endTimeMs = sampleToMs(ef.endSample, sampleRate, baseTimeMs);
            ef.typeTag = QStringLiteral("CAN ERR");
            ef.idText = QStringLiteral("ERR");
            ef.dataText = QStringLiteral("-");
            ef.detailText = QStringLiteral("检测到 CAN 错误帧 / 位填充错误（连续 6 同极性位）");
            ef.statusText = QStringLiteral("位填充错误");
            ef.overlayShortText = QStringLiteral("CAN ERR (Stuff)");
            ef.hasError = true;
            ef.spans.append(BusOverlaySpan{ef.startTimeMs, ef.endTimeMs, QStringLiteral("STUFF ERR"), BusOverlayRole::Error});
            res.frames.append(ef);
            pos = int(stuffErrEnd) + 1;
            while (pos < n && logic.at(pos - 1) == 0) ++pos;
            continue;
        }
        if (!ok) {
            pos = sofSample + int(spb);
            continue;
        }

        auto extractUint = [&](int startIdx, int count) -> quint32 {
            quint32 v = 0;
            for (int k = 0; k < count; ++k) {
                v = (v << 1) | (destuffed.at(startIdx + k) & 1u);
            }
            return v;
        };

        const quint32 baseId = extractUint(1, 11);
        const bool isExt = (destuffed.at(13) == 1);
        quint32 fullId = baseId;
        bool isRtr = false;
        int dlcBitIdx = 0;

        if (!isExt) {
            isRtr = (destuffed.at(12) == 1);
            ok = pullBits(5); // r0(1) + DLC(4)
            dlcBitIdx = 15;
        } else {
            ok = pullBits(25); // ExtID(18) + RTR(1) + r1(1) + r0(1) + DLC(4)
            if (ok) {
                const quint32 extId = extractUint(14, 18);
                fullId = (baseId << 18) | extId;
                isRtr = (destuffed.at(32) == 1);
                dlcBitIdx = 35;
            }
        }

        int dlc = 0;
        int dataBytes = 0;
        int dataStartBit = 0;
        int crcStartBit = 0;
        if (ok) {
            dlc = int(extractUint(dlcBitIdx, 4));
            dataBytes = isRtr ? 0 : qMin(dlc, 8);
            dataStartBit = dlcBitIdx + 4;
            ok = pullBits(dataBytes * 8);
            crcStartBit = dataStartBit + dataBytes * 8;
        }
        if (ok) {
            ok = pullBits(15); // CRC-15
        }

        if (!ok) {
            if (stuffError) {
                BusDecodedFrame ef;
                ef.index = res.frames.size();
                ef.startSample = quint64(sofSample);
                ef.endSample = quint64(qMin<double>(n - 1, stuffErrEnd));
                ef.startTimeMs = sampleToMs(ef.startSample, sampleRate, baseTimeMs);
                ef.endTimeMs = sampleToMs(ef.endSample, sampleRate, baseTimeMs);
                ef.typeTag = QStringLiteral("CAN ERR");
                ef.idText = isExt ? hexPrefixed(fullId, 8) : hexPrefixed(baseId, 3);
                ef.dataText = QStringLiteral("-");
                ef.detailText = QStringLiteral("数据/CRC区位填充错误（已去填充 %1 位）").arg(stuffBitsRemoved);
                ef.statusText = QStringLiteral("位填充错误");
                ef.overlayShortText = QStringLiteral("CAN STUFF ERR");
                ef.hasError = true;
                ef.primaryId = fullId;
                ef.isExtended = isExt;
                ef.spans.append(BusOverlaySpan{ef.startTimeMs, ef.endTimeMs, QStringLiteral("STUFF ERR"), BusOverlayRole::Error});
                res.frames.append(ef);
                pos = int(stuffErrEnd) + 1;
                while (pos < n && logic.at(pos - 1) == 0) ++pos;
                continue;
            }
            pos = sofSample + int(spb);
            continue;
        }

        // CRC 校验（范围：SOF..数据场末尾，即 destuffed[0..crcStartBit-1]）
        const quint16 rxCrc = quint16(extractUint(crcStartBit, 15));
        QVector<quint8> crcInput(crcStartBit);
        for (int k = 0; k < crcStartBit; ++k) crcInput[k] = destuffed.at(k);
        const quint16 expCrc = computeCanCrc15(crcInput);
        const bool crcOk = (rxCrc == expCrc);

        // 读取固定非填充尾部：CRC Delim(1) + ACK Slot(1) + ACK Delim(1) + EOF(7)
        quint8 crcDelim = 1, ackSlot = 1, ackDelim = 1;
        double crcDelimS = 0, crcDelimE = 0, ackS = 0, ackE = 0, ackDelimS = 0, ackDelimE = 0;
        double eofEnd = bitEnds.last();
        bool tailOk = readNextRawBit(crcDelim, crcDelimS, crcDelimE) &&
                      readNextRawBit(ackSlot, ackS, ackE) &&
                      readNextRawBit(ackDelim, ackDelimS, ackDelimE);
        bool eofOk = true;
        if (tailOk) {
            eofEnd = ackDelimE;
            for (int e = 0; e < 7; ++e) {
                quint8 eb = 1;
                double es = 0, ee = 0;
                if (!readNextRawBit(eb, es, ee)) { eofOk = false; break; }
                if (eb != 1) eofOk = false;
                eofEnd = ee;
            }
        }

        BusDecodedFrame f;
        f.index = res.frames.size();
        f.startSample = quint64(sofSample);
        f.endSample = quint64(qMin<double>(n - 1, eofEnd));
        f.startTimeMs = sampleToMs(f.startSample, sampleRate, baseTimeMs);
        f.endTimeMs = sampleToMs(f.endSample, sampleRate, baseTimeMs);
        f.primaryId = fullId;
        f.isExtended = isExt;
        f.isReadOrRtr = isRtr;

        f.typeTag = isExt
            ? (isRtr ? QStringLiteral("CAN EXT RTR") : QStringLiteral("CAN EXT"))
            : (isRtr ? QStringLiteral("CAN STD RTR") : QStringLiteral("CAN STD"));
        f.idText = isExt ? hexPrefixed(fullId, 8) : hexPrefixed(fullId, 3);

        // Spans
        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(bitStarts.at(0)), sampleRate, baseTimeMs),
            sampleToMs(quint64(bitEnds.at(0)), sampleRate, baseTimeMs),
            QStringLiteral("SOF"), BusOverlayRole::Control
        });
        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(bitStarts.at(1)), sampleRate, baseTimeMs),
            sampleToMs(quint64(bitEnds.at(isExt ? 31 : 11)), sampleRate, baseTimeMs),
            QStringLiteral("ID:%1").arg(f.idText), BusOverlayRole::Address
        });
        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(bitStarts.at(dlcBitIdx)), sampleRate, baseTimeMs),
            sampleToMs(quint64(bitEnds.at(dlcBitIdx + 3)), sampleRate, baseTimeMs),
            QStringLiteral("DLC:%1").arg(dlc), BusOverlayRole::Meta
        });

        QStringList dataTokens;
        for (int bi = 0; bi < dataBytes; ++bi) {
            const quint8 val = quint8(extractUint(dataStartBit + bi * 8, 8));
            f.payloadValues.append(val);
            const QString tok = formatByteWithRadix(val, cfg.radix);
            dataTokens << tok;
            f.spans.append(BusOverlaySpan{
                sampleToMs(quint64(bitStarts.at(dataStartBit + bi * 8)), sampleRate, baseTimeMs),
                sampleToMs(quint64(bitEnds.at(dataStartBit + bi * 8 + 7)), sampleRate, baseTimeMs),
                tok, BusOverlayRole::Data
            });
        }
        f.dataText = isRtr
            ? QStringLiteral("RTR(DLC=%1)").arg(dlc)
            : (dataTokens.isEmpty() ? QStringLiteral("-") : dataTokens.join(QLatin1Char(' ')));

        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(bitStarts.at(crcStartBit)), sampleRate, baseTimeMs),
            sampleToMs(quint64(bitEnds.at(crcStartBit + 14)), sampleRate, baseTimeMs),
            QStringLiteral("CRC:%1").arg(rxCrc, 4, 16, QLatin1Char('0')).toUpper(),
            crcOk ? BusOverlayRole::Meta : BusOverlayRole::Error
        });
        const bool ackOk = tailOk && (ackSlot == 0);
        if (tailOk) {
            f.spans.append(BusOverlaySpan{
                sampleToMs(quint64(ackS), sampleRate, baseTimeMs),
                sampleToMs(quint64(ackE), sampleRate, baseTimeMs),
                ackOk ? QStringLiteral("ACK") : QStringLiteral("NACK"),
                ackOk ? BusOverlayRole::Meta : BusOverlayRole::Error
            });
        }

        QStringList errs;
        if (!crcOk) {
            errs << QStringLiteral("CRC错(收0x%1 算0x%2)")
                .arg(rxCrc, 4, 16, QLatin1Char('0')).toUpper()
                .arg(expCrc, 4, 16, QLatin1Char('0')).toUpper();
        }
        if (!tailOk || crcDelim != 1 || ackDelim != 1) errs << QStringLiteral("界定符错");
        if (tailOk && !ackOk) errs << QStringLiteral("无ACK");
        if (!eofOk) errs << QStringLiteral("EOF错");

        f.hasError = !errs.isEmpty();
        f.statusText = f.hasError ? errs.join(QStringLiteral("; ")) : QStringLiteral("OK");
        f.detailText = QStringLiteral("ID=%1 %2 DLC=%3 CRC=0x%4(%5) %6 去填充=%7")
            .arg(f.idText,
                 isExt ? QStringLiteral("29b") : QStringLiteral("11b"))
            .arg(dlc)
            .arg(rxCrc, 4, 16, QLatin1Char('0')).toUpper()
            .arg(crcOk ? QStringLiteral("OK") : QStringLiteral("ERR"))
            .arg(ackOk ? QStringLiteral("ACK") : QStringLiteral("NACK"))
            .arg(stuffBitsRemoved);
        f.overlayShortText = QStringLiteral("%1 [%2]").arg(f.idText, dataTokens.mid(0, 4).join(QLatin1Char(' ')));
        if (dataTokens.size() > 4) f.overlayShortText += QStringLiteral("…");

        if (dbcDb && !isRtr) {
            QString msgName;
            const QString dbcStr = dbcDb->unpackFrameSignals(fullId, isExt, f.payloadValues, &msgName);
            if (!dbcStr.isEmpty()) {
                f.detailText += QStringLiteral(" | DBC: ") + dbcStr;
                if (!msgName.isEmpty())
                    f.overlayShortText = QStringLiteral("%1(%2)").arg(msgName, f.idText);
            }
        }

        res.frames.append(f);
        pos = qMax(sofSample + int(spb), int(eofEnd) - int(spb));
        while (pos < n && logic.at(pos - 1) == 0) ++pos;
    }

    res.summaryNote = QStringLiteral("CAN (%1 kbps)：%2 帧，%3 处异常")
        .arg(cfg.bitrate / 1000.0, 0, 'f', 0).arg(res.frames.size()).arg(res.totalErrorFrames());
    return res;
}

void synthesizeCanWaveform(const QVector<CanSynthFrame> &frames,
                           int bitrate,
                           double sampleRate,
                           bool differential,
                           QVector<double> &outChA,
                           QVector<double> &outChB)
{
    outChA.clear();
    outChB.clear();
    if (bitrate <= 0 || sampleRate <= 0.0) return;

    const int spb = qMax(4, int(std::lround(sampleRate / double(bitrate))));
    auto pushBit = [&](quint8 busBit) {
        // busBit: 0 = dominant, 1 = recessive
        const double va = differential ? (busBit == 0 ? 3.5 : 2.5) : (busBit == 0 ? 0.0 : 3.3);
        const double vb = differential ? (busBit == 0 ? 1.5 : 2.5) : 0.0;
        for (int i = 0; i < spb; ++i) {
            outChA.append(va);
            if (differential) outChB.append(vb);
        }
    };
    auto pushIdle = [&](int bits) {
        for (int i = 0; i < bits; ++i) pushBit(1);
    };

    pushIdle(12);
    for (const auto &fr : frames) {
        QVector<quint8> bits;
        auto appendBits = [&](quint32 v, int count) {
            for (int k = count - 1; k >= 0; --k) bits.append(quint8((v >> k) & 1u));
        };
        bits.append(0); // SOF
        if (!fr.extended) {
            appendBits(fr.id & 0x7FFu, 11);
            bits.append(fr.rtr ? 1 : 0);
            bits.append(0); // IDE=0
            bits.append(0); // r0
        } else {
            appendBits((fr.id >> 18) & 0x7FFu, 11);
            bits.append(1); // SRR=1
            bits.append(1); // IDE=1
            appendBits(fr.id & 0x3FFFFu, 18);
            bits.append(fr.rtr ? 1 : 0);
            bits.append(0); // r1
            bits.append(0); // r0
        }
        const quint8 dlc = (!fr.rtr && !fr.data.isEmpty()) ? quint8(qMin(8, fr.data.size())) : fr.dlc;
        appendBits(dlc & 0xFu, 4);
        if (!fr.rtr) {
            const int nBytes = qMin<int>(dlc, fr.data.size());
            for (int i = 0; i < nBytes; ++i) appendBits(fr.data.at(i), 8);
        }
        quint16 crc = computeCanCrc15(bits);
        if (fr.corruptCrc) crc ^= 0x0001u;
        appendBits(crc, 15);

        if (fr.injectStuffError) {
            // 连续发射 6 个显性位制造位填充错误
            for (int k = 0; k < 6; ++k) pushBit(0);
            pushIdle(14);
            continue;
        }

        // 执行 CAN 位填充
        int sameRun = 0;
        int lastBit = -1;
        for (quint8 b : bits) {
            pushBit(b);
            if (int(b) == lastBit) {
                ++sameRun;
            } else {
                sameRun = 1;
                lastBit = int(b);
            }
            if (sameRun == 5) {
                const quint8 stuff = quint8(1 - b);
                pushBit(stuff);
                sameRun = 1;
                lastBit = int(stuff);
            }
        }
        // CRC Delim (1), ACK Slot (0=ACK / 1=NACK), ACK Delim (1), EOF (7x1) + IFS (3x1)
        pushBit(1);
        pushBit(fr.ack ? 0 : 1);
        pushBit(1);
        pushIdle(12);
    }
}

// ============================================================================
// 3. ARINC 429 解码器（双极性归零 RZ / 32-bit 字：八进制 Label / SDI / Data / SSM / 奇偶）
// ============================================================================

QString formatArinc429Engineering(quint8 labelOctal, quint32 data19, quint8 ssm)
{
    struct BnrLabelEntry {
        quint8 labelOctal;
        const char *name;
        double fullScale;
        const char *unit;
        int decimals;
    };
    static const BnrLabelEntry kTable[] = {
        {0100, "选定航向",     180.0,    "°",      2},
        {0203, "气压高度",     131072.0, "ft",     1},
        {0204, "修正气压高度", 131072.0, "ft",     1},
        {0205, "马赫数",       4.096,    "Mach",   4},
        {0206, "计算空速",     1024.0,   "kt",     2},
        {0210, "真空速",       2048.0,   "kt",     2},
        {0211, "总温(TAT)",    512.0,    "°C",     2},
        {0212, "升降速度",     32768.0,  "ft/min", 0},
        {0310, "当前纬度",     180.0,    "°",      4},
        {0311, "当前经度",     180.0,    "°",      4},
        {0312, "地速",         4096.0,   "kt",     2},
        {0314, "真航向",       180.0,    "°",      2},
        {0320, "磁航向",       180.0,    "°",      2},
        {0324, "俯仰角",       180.0,    "°",      2},
        {0325, "横滚角",       180.0,    "°",      2},
    };
    static const char *const kSsmNames[4] = {
        "FW(故障)", "NCD(无数据)", "FT(测试)", "NO(正常)"
    };
    const QString ssmText = QString::fromUtf8(kSsmNames[ssm & 0x3u]);

    for (const auto &e : kTable) {
        if (e.labelOctal == labelOctal) {
            const qint32 signed19 = (data19 & 0x40000u)
                ? qint32(data19 | ~0x7FFFFu)
                : qint32(data19 & 0x7FFFFu);
            const double val = double(signed19) * (e.fullScale / 262144.0);
            return QStringLiteral("%1=%2 %3 [%4]")
                .arg(QString::fromUtf8(e.name))
                .arg(val, 0, 'f', e.decimals)
                .arg(QString::fromUtf8(e.unit), ssmText);
        }
    }
    return QStringLiteral("SSM=%1").arg(ssmText);
}

quint32 encodeArinc429Word(const Arinc429WordSpec &spec)
{
    // 返回 32-bit 逻辑字：bit[0..7]=Label(b8..b1 发送序)，bit[8..9]=SDI，bit[10..28]=Data，bit[29..30]=SSM，bit[31]=Parity
    quint32 w = 0;
    for (int k = 0; k < 8; ++k) {
        // 标准 Label 按 MSB (bit7) 先发
        if ((spec.labelOctal >> (7 - k)) & 1u) w |= (1u << k);
    }
    w |= (quint32(spec.sdi & 0x3u) << 8);
    w |= (quint32(spec.data & 0x7FFFFu) << 10);
    w |= (quint32(spec.ssm & 0x3u) << 29);

    int ones = 0;
    for (int k = 0; k < 31; ++k) {
        if ((w >> k) & 1u) ++ones;
    }
    bool parityBit = spec.oddParity ? ((ones & 1) == 0) : ((ones & 1) == 1);
    if (spec.corruptParity) parityBit = !parityBit;
    if (parityBit) w |= (1u << 31);
    return w;
}

BusDecodeResult decodeArinc429(const Arinc429DecoderConfig &cfg,
                               double sampleRate,
                               double baseTimeMs,
                               const QVector<double> &chAPhys,
                               const QVector<double> &chBPhys)
{
    BusDecodeResult res;
    res.bus = ProtocolBusKind::Arinc429;
    res.sampleRate = sampleRate;
    const QVector<double> sig = buildEffectiveSignal(chAPhys, chBPhys, cfg.differential);
    const int n = sig.size();
    if (n < 16 || sampleRate <= 0.0 || cfg.bitrate <= 0) {
        res.summaryNote = QStringLiteral("等待 ARINC 429 采样数据");
        return res;
    }
    const double spb = sampleRate / double(cfg.bitrate);
    if (spb < 3.0) {
        res.overviewTooCoarse = true;
        res.summaryNote = QStringLiteral("采样率不足（每比特仅 %1 点，建议 ≥ 4）").arg(spb, 0, 'f', 1);
        return res;
    }
    res.valid = true;

    const QVector<qint8> tri = digitizeTriState(sig, cfg.highThreshV, cfg.lowThreshV, cfg.hysteresisV);
    const int minPulseSamples = qMax(1, int(std::floor(spb * 0.15)));
    const QVector<TriRun> runs = buildTriRuns(tri, qMax(1, minPulseSamples / 2));

    struct RzBit {
        quint8 bit = 0;
        int start = 0;
        int end = 0;
    };

    QVector<RzBit> pulses;
    for (const auto &r : runs) {
        if (r.state != 0 && r.length() >= minPulseSamples) {
            pulses.append(RzBit{quint8(r.state > 0 ? 1 : 0), r.start, r.end});
        }
    }

    const double wordGapSamples = spb * 2.2;
    int idx = 0;
    while (idx < pulses.size()) {
        int endIdx = idx + 1;
        while (endIdx < pulses.size() && (endIdx - idx) < 32) {
            const double gap = double(pulses.at(endIdx).start - pulses.at(endIdx - 1).end);
            if (gap >= wordGapSamples) break;
            ++endIdx;
        }
        const int bitCount = endIdx - idx;
        if (bitCount < 4) {
            idx = endIdx;
            continue;
        }

        BusDecodedFrame f;
        f.index = res.frames.size();
        f.startSample = quint64(pulses.at(idx).start);
        f.endSample = quint64(pulses.at(endIdx - 1).end);
        f.startTimeMs = sampleToMs(f.startSample, sampleRate, baseTimeMs);
        f.endTimeMs = sampleToMs(f.endSample, sampleRate, baseTimeMs);
        f.typeTag = QStringLiteral("A429");

        if (bitCount != 32) {
            f.idText = QStringLiteral("INC");
            f.dataText = QStringLiteral("%1 bits").arg(bitCount);
            f.detailText = QStringLiteral("ARINC 429 残缺字（仅收到 %1 / 32 位）").arg(bitCount);
            f.statusText = QStringLiteral("字长残缺(%1b)").arg(bitCount);
            f.overlayShortText = QStringLiteral("A429 INC(%1b)").arg(bitCount);
            f.hasError = true;
            f.spans.append(BusOverlaySpan{f.startTimeMs, f.endTimeMs, f.overlayShortText, BusOverlayRole::Error});
            res.frames.append(f);
            idx = endIdx;
            continue;
        }

        quint8 label = 0;
        for (int k = 0; k < 8; ++k) {
            label = quint8((label << 1) | pulses.at(idx + k).bit);
        }
        const quint8 sdi = quint8(pulses.at(idx + 8).bit | (pulses.at(idx + 9).bit << 1));
        quint32 data19 = 0;
        for (int k = 0; k < 19; ++k) {
            data19 |= (quint32(pulses.at(idx + 10 + k).bit) << k);
        }
        const quint8 ssm = quint8(pulses.at(idx + 29).bit | (pulses.at(idx + 30).bit << 1));
        const quint8 parityBit = pulses.at(idx + 31).bit;

        int ones = 0;
        for (int k = 0; k < 32; ++k) ones += pulses.at(idx + k).bit;
        const bool parityOk = cfg.oddParity ? ((ones & 1) == 1) : ((ones & 1) == 0);

        const QString labelOct = QStringLiteral("%1").arg(label, 3, 8, QLatin1Char('0'));
        f.primaryId = label;
        f.payloadValues = {quint32(sdi), data19, quint32(ssm), quint32(parityBit)};
        f.idText = QStringLiteral("L%1 (SDI=%2)").arg(labelOct).arg(sdi);
        f.dataText = formatUintWithRadix(data19, 19, cfg.radix);
        f.hasError = !parityOk;
        f.statusText = parityOk ? QStringLiteral("OK") : QStringLiteral("奇偶校验错");
        f.detailText = QStringLiteral("Label=%1(oct)/%2 | SDI=%3 | Data=%4 | SSM=%5 | P=%6(%7)")
            .arg(labelOct)
            .arg(hexPrefixed(label, 2))
            .arg(sdi)
            .arg(f.dataText)
            .arg(ssm)
            .arg(parityBit)
            .arg(parityOk ? QStringLiteral("OK") : QStringLiteral("ERR"));
        if (cfg.decodeEngineeringUnits) {
            const QString eng = formatArinc429Engineering(label, data19, ssm);
            if (!eng.isEmpty())
                f.detailText += QStringLiteral(" | ") + eng;
        }
        f.overlayShortText = QStringLiteral("L%1: %2 SSM=%3").arg(labelOct, f.dataText).arg(ssm);

        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(pulses.at(idx).start), sampleRate, baseTimeMs),
            sampleToMs(quint64(pulses.at(idx + 7).end), sampleRate, baseTimeMs),
            QStringLiteral("L%1").arg(labelOct), BusOverlayRole::Address
        });
        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(pulses.at(idx + 8).start), sampleRate, baseTimeMs),
            sampleToMs(quint64(pulses.at(idx + 9).end), sampleRate, baseTimeMs),
            QStringLiteral("SDI:%1").arg(sdi), BusOverlayRole::Meta
        });
        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(pulses.at(idx + 10).start), sampleRate, baseTimeMs),
            sampleToMs(quint64(pulses.at(idx + 28).end), sampleRate, baseTimeMs),
            f.dataText, BusOverlayRole::Data
        });
        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(pulses.at(idx + 29).start), sampleRate, baseTimeMs),
            sampleToMs(quint64(pulses.at(idx + 30).end), sampleRate, baseTimeMs),
            QStringLiteral("SSM:%1").arg(ssm), BusOverlayRole::Meta
        });
        f.spans.append(BusOverlaySpan{
            sampleToMs(quint64(pulses.at(idx + 31).start), sampleRate, baseTimeMs),
            sampleToMs(quint64(pulses.at(idx + 31).end), sampleRate, baseTimeMs),
            parityOk ? QStringLiteral("P:%1").arg(parityBit) : QStringLiteral("P:ERR"),
            parityOk ? BusOverlayRole::Meta : BusOverlayRole::Error
        });

        res.frames.append(f);
        idx = endIdx;
    }

    res.summaryNote = QStringLiteral("ARINC 429 (%1 kbps)：%2 字，%3 处异常")
        .arg(cfg.bitrate / 1000.0, 0, 'f', 1).arg(res.frames.size()).arg(res.totalErrorFrames());
    return res;
}

void synthesizeArinc429Waveform(const QVector<Arinc429WordSpec> &words,
                                int bitrate,
                                double sampleRate,
                                bool differential,
                                QVector<double> &outChA,
                                QVector<double> &outChB)
{
    outChA.clear();
    outChB.clear();
    if (bitrate <= 0 || sampleRate <= 0.0) return;

    const int spb = qMax(4, int(std::lround(sampleRate / double(bitrate))));
    const int half = qMax(2, spb / 2);
    const int rest = qMax(2, spb - half);

    auto pushState = [&](qint8 st, int count) {
        // 标准 ARINC 429 差分：HI = +10V (A=+5, B=-5), LO = -10V (A=-5, B=+5), NULL = 0V
        const double va = differential ? (st > 0 ? 5.0 : (st < 0 ? -5.0 : 0.0))
                                       : (st > 0 ? 10.0 : (st < 0 ? -10.0 : 0.0));
        const double vb = differential ? -va : 0.0;
        for (int i = 0; i < count; ++i) {
            outChA.append(va);
            if (differential) outChB.append(vb);
        }
    };

    pushState(0, spb * 6);
    for (const auto &spec : words) {
        const quint32 w = encodeArinc429Word(spec);
        for (int k = 0; k < 32; ++k) {
            const qint8 st = ((w >> k) & 1u) ? 1 : -1;
            pushState(st, half);
            pushState(0, rest);
        }
        pushState(0, spb * 5); // 标准 >=4 bit 字间 NULL 间隔
    }
}

// ============================================================================
// 4. MIL-STD-1553B 解码器（曼彻斯特 II / 3us 命令·状态·数据同步头 / 16b + 奇校验）
// ============================================================================

quint16 packMil1553Command(quint8 rtAddr, bool transmit, quint8 subAddr, quint8 wordCount)
{
    return quint16(((rtAddr & 0x1Fu) << 11) | ((transmit ? 1u : 0u) << 10) |
                   ((subAddr & 0x1Fu) << 5) | (wordCount & 0x1Fu));
}

BusDecodeResult decodeMil1553(const Mil1553DecoderConfig &cfg,
                              double sampleRate,
                              double baseTimeMs,
                              const QVector<double> &chAPhys,
                              const QVector<double> &chBPhys)
{
    BusDecodeResult res;
    res.bus = ProtocolBusKind::Mil1553;
    res.sampleRate = sampleRate;
    const QVector<double> sig = buildEffectiveSignal(chAPhys, chBPhys, cfg.differential);
    const int n = sig.size();
    if (n < 32 || sampleRate <= 0.0 || cfg.bitrate <= 0) {
        res.summaryNote = QStringLiteral("等待 MIL-STD-1553B 采样数据");
        return res;
    }
    const double spb = sampleRate / double(cfg.bitrate); // 1 Mbps -> 1.0 us / bit
    if (spb < 4.0) {
        res.overviewTooCoarse = true;
        res.summaryNote = QStringLiteral("采样率不足（每比特仅 %1 点，1553B 建议 ≥ 4）").arg(spb, 0, 'f', 1);
        return res;
    }
    res.valid = true;

    const QVector<qint8> tri = digitizeTriState(sig, cfg.highThreshV, cfg.lowThreshV, cfg.hysteresisV);
    const QVector<TriRun> runs = buildTriRuns(tri, qMax(1, int(std::floor(spb * 0.12))));

    struct Active1553Tx {
        bool open = false;
        int cmdFrameIdx = -1;
        int stsFrameIdx = -1;
        quint8 rt = 0;
        bool tr = false; // false = BC->RT (RX), true = RT->BC (TX)
        quint8 sa = 0;
        int expectedData = 0;
        int receivedData = 0;
        bool gotStatus = false;
        double bcLastWordEndSample = -1e9;
    } tx;

    auto closeOpenTxOnInterruption = [&]() {
        if (!tx.open || !cfg.checkTransactionRules) {
            tx = Active1553Tx{};
            return;
        }
        if (tx.rt != 31 && !tx.gotStatus && tx.cmdFrameIdx >= 0 && tx.cmdFrameIdx < res.frames.size()) {
            auto &cf = res.frames[tx.cmdFrameIdx];
            cf.hasError = true;
            const QString note = QStringLiteral("RT%1无状态响应").arg(tx.rt);
            cf.statusText = (cf.statusText == QStringLiteral("OK")) ? note : (cf.statusText + QStringLiteral("; ") + note);
        } else if (tx.gotStatus && tx.receivedData != tx.expectedData &&
                   tx.stsFrameIdx >= 0 && tx.stsFrameIdx < res.frames.size()) {
            auto &sf = res.frames[tx.stsFrameIdx];
            sf.hasError = true;
            const QString note = QStringLiteral("字数不符(实收%1/期望%2)").arg(tx.receivedData).arg(tx.expectedData);
            sf.statusText = (sf.statusText == QStringLiteral("OK")) ? note : (sf.statusText + QStringLiteral("; ") + note);
        }
        tx = Active1553Tx{};
    };

    double lastWordEndSample = -1e9;

    int ri = 0;
    while (ri + 1 < runs.size()) {
        const TriRun &r0 = runs.at(ri);
        const TriRun &r1 = runs.at(ri + 1);
        if (r0.state == 0 || r1.state == 0 || r1.state != -r0.state) {
            ++ri;
            continue;
        }
        const double len0 = double(r0.length());
        const double len1 = double(r1.length());
        // 同步头前半为 1.5T（或连续字与前一字校验后半同极合并成 2.0T），后半为 1.5T（或与 bit0 同极合并成 2.0T）
        if (len0 < 1.15 * spb || len0 > 2.40 * spb ||
            len1 < 1.15 * spb || len1 > 2.40 * spb) {
            ++ri;
            continue;
        }

        const double syncMid = double(r1.start);
        const double syncStart = qMax(double(r0.start), syncMid - 1.5 * spb);
        const double bit0Start = syncMid + 1.5 * spb;
        const double wordEnd = bit0Start + 17.0 * spb;
        if (wordEnd > double(n) + 0.5 * spb) {
            ++ri;
            continue;
        }

        const bool isCmdOrStsSync = (r0.state > 0); // +1.5T -> -1.5T = Cmd/Sts; -1.5T -> +1.5T = Data
        quint16 payload16 = 0;
        quint8 parityBit = 0;
        int manchErrors = 0;
        int ones = 0;

        for (int b = 0; b < 17; ++b) {
            const int s1 = qBound(0, int(std::llround(bit0Start + (double(b) + 0.25) * spb)), n - 1);
            const int s2 = qBound(0, int(std::llround(bit0Start + (double(b) + 0.75) * spb)), n - 1);
            const qint8 h1 = tri.at(s1);
            const qint8 h2 = tri.at(s2);
            quint8 bitVal = 0;
            if (h1 > 0 && h2 < 0) {
                bitVal = 1;
            } else if (h1 < 0 && h2 > 0) {
                bitVal = 0;
            } else {
                ++manchErrors;
                bitVal = (h1 > 0) ? 1 : 0;
            }
            if (b < 16) {
                payload16 = quint16((payload16 << 1) | bitVal);
            } else {
                parityBit = bitVal;
            }
            ones += bitVal;
        }

        const bool parityOk = ((ones & 1) == 1); // MIL-STD-1553B 固定奇校验
        const double gapFromPrevUs = (lastWordEndSample > -1e8)
            ? ((syncStart - lastWordEndSample) * 1e6 / sampleRate)
            : 1e6;

        Mil1553WordKind wordKind = Mil1553WordKind::Data;
        double rtRespUs = -1.0;
        if (isCmdOrStsSync) {
            const quint8 candRt = quint8((payload16 >> 11) & 0x1Fu);
            const bool awaitingSts = tx.open && !tx.gotStatus && tx.rt != 31 &&
                                     (tx.tr ? (tx.receivedData == 0) : true);
            const double candRespUs = (tx.bcLastWordEndSample > -1e8)
                ? ((syncStart - tx.bcLastWordEndSample) * 1e6 / sampleRate)
                : -1.0;
            if (awaitingSts && candRespUs >= 1.5 && candRespUs <= 32.0 && candRt == tx.rt) {
                wordKind = Mil1553WordKind::Status;
                rtRespUs = candRespUs;
            } else if (!tx.open && gapFromPrevUs >= 2.0 && gapFromPrevUs <= 14.0) {
                wordKind = Mil1553WordKind::Status;
                rtRespUs = gapFromPrevUs;
            } else {
                closeOpenTxOnInterruption();
                wordKind = Mil1553WordKind::Command;
            }
        }

        BusDecodedFrame f;
        f.index = res.frames.size();
        f.startSample = quint64(qMax(0.0, syncStart));
        f.endSample = quint64(qMin<double>(n - 1, wordEnd));
        f.startTimeMs = sampleToMs(f.startSample, sampleRate, baseTimeMs);
        f.endTimeMs = sampleToMs(f.endSample, sampleRate, baseTimeMs);
        f.payloadValues = {quint32(payload16), quint32(parityBit)};

        QStringList errs;
        if (manchErrors > 0) errs << QStringLiteral("曼彻斯特错(%1位)").arg(manchErrors);
        if (!parityOk) errs << QStringLiteral("奇偶校验错");

        const QString hex16 = formatUintWithRadix(payload16, 16, cfg.radix);
        if (wordKind == Mil1553WordKind::Command) {
            const quint8 rt = quint8((payload16 >> 11) & 0x1Fu);
            const bool tr = ((payload16 >> 10) & 1u) != 0;
            const quint8 sa = quint8((payload16 >> 5) & 0x1Fu);
            const quint8 wcRaw = quint8(payload16 & 0x1Fu);
            const bool isModeCode = (sa == 0 || sa == 31);
            const int wc = isModeCode ? ((wcRaw >= 16) ? 1 : 0) : ((wcRaw == 0) ? 32 : int(wcRaw));
            f.primaryId = rt;
            f.isReadOrRtr = tr;
            f.typeTag = QStringLiteral("1553 CMD");
            f.idText = isModeCode
                ? QStringLiteral("RT%1 MC%2").arg(rt).arg(wcRaw)
                : QStringLiteral("RT%1 %2 SA%3").arg(rt).arg(tr ? QStringLiteral("T") : QStringLiteral("R")).arg(sa);
            f.dataText = isModeCode
                ? QStringLiteral("MC=%1 (%2)").arg(wcRaw).arg(hex16)
                : QStringLiteral("WC=%1 (%2)").arg(wc).arg(hex16);
            f.detailText = QStringLiteral("CMD: RT=%1 T/R=%2(%3) SA=%4 %5=%6 Raw=%7 P=%8")
                .arg(rt).arg(tr ? 1 : 0).arg(tr ? QStringLiteral("RT→BC") : QStringLiteral("BC→RT"))
                .arg(sa)
                .arg(isModeCode ? QStringLiteral("MC") : QStringLiteral("WC"))
                .arg(isModeCode ? int(wcRaw) : wc)
                .arg(hex16).arg(parityBit);
            f.overlayShortText = QStringLiteral("CMD RT%1 %2 SA%3 WC%4").arg(rt).arg(tr ? QStringLiteral("T") : QStringLiteral("R")).arg(sa).arg(wc);

            tx = Active1553Tx{};
            tx.open = true;
            tx.cmdFrameIdx = f.index;
            tx.rt = rt;
            tx.tr = tr;
            tx.sa = sa;
            tx.expectedData = wc;
            tx.bcLastWordEndSample = wordEnd;
            if (rt == 31 && !tr && wc == 0)
                tx.open = false;
        } else if (wordKind == Mil1553WordKind::Status) {
            const quint8 rt = quint8((payload16 >> 11) & 0x1Fu);
            const bool msgErr = ((payload16 >> 10) & 1u) != 0;
            const bool busy   = ((payload16 >> 3) & 1u) != 0;
            const bool tf     = (payload16 & 1u) != 0;
            f.primaryId = rt;
            f.typeTag = QStringLiteral("1553 STS");
            f.idText = QStringLiteral("RT%1 STS").arg(rt);
            f.dataText = hex16;
            f.detailText = QStringLiteral("STS: RT=%1 ME=%2 BUSY=%3 TF=%4 Raw=%5 P=%6")
                .arg(rt).arg(msgErr ? 1 : 0).arg(busy ? 1 : 0).arg(tf ? 1 : 0).arg(hex16).arg(parityBit);
            if (rtRespUs >= 0.0) {
                f.detailText += QStringLiteral(" | RT响应=%1us").arg(rtRespUs, 0, 'f', 1);
                if (cfg.checkTransactionRules) {
                    if (rtRespUs > 12.0)
                        errs << QStringLiteral("RT响应超时(%1us>12us)").arg(rtRespUs, 0, 'f', 1);
                    else if (rtRespUs < 4.0)
                        errs << QStringLiteral("RT响应过早(%1us<4us)").arg(rtRespUs, 0, 'f', 1);
                }
            }
            if (tx.open) {
                tx.gotStatus = true;
                tx.stsFrameIdx = f.index;
                if (!tx.tr) {
                    f.detailText += QStringLiteral(" | 事务=BC→RT%1 Data=%2/%3")
                        .arg(tx.rt).arg(tx.receivedData).arg(tx.expectedData);
                    if (cfg.checkTransactionRules && tx.receivedData != tx.expectedData) {
                        errs << QStringLiteral("字数不符(实收%1/期望%2)").arg(tx.receivedData).arg(tx.expectedData);
                    }
                    tx.open = false;
                } else if (tx.expectedData == 0) {
                    f.detailText += QStringLiteral(" | 事务=RT%1→BC Data=0/0").arg(tx.rt);
                    tx.open = false;
                }
            }
            f.overlayShortText = QStringLiteral("STS RT%1 %2").arg(rt).arg(hex16);
        } else {
            f.typeTag = QStringLiteral("1553 DATA");
            f.idText = QStringLiteral("DATA");
            f.dataText = hex16;
            f.detailText = QStringLiteral("DATA: %1 P=%2").arg(hex16).arg(parityBit);
            f.overlayShortText = QStringLiteral("DATA %1").arg(hex16);

            if (tx.open) {
                if (gapFromPrevUs > 16.0) {
                    closeOpenTxOnInterruption();
                } else {
                    ++tx.receivedData;
                    if (!tx.tr) {
                        tx.bcLastWordEndSample = wordEnd;
                        if (tx.rt == 31 && tx.receivedData >= tx.expectedData)
                            tx.open = false;
                    } else if (tx.gotStatus && tx.receivedData >= tx.expectedData) {
                        if (tx.stsFrameIdx >= 0 && tx.stsFrameIdx < res.frames.size()) {
                            res.frames[tx.stsFrameIdx].detailText += QStringLiteral(" | 事务=RT%1→BC Data=%2/%3")
                                .arg(tx.rt).arg(tx.receivedData).arg(tx.expectedData);
                        }
                        tx.open = false;
                    }
                }
            }
        }

        f.hasError = !errs.isEmpty();
        f.statusText = f.hasError ? errs.join(QStringLiteral("; ")) : QStringLiteral("OK");

        const double syncEndMs = sampleToMs(quint64(bit0Start), sampleRate, baseTimeMs);
        const double parityStartMs = sampleToMs(quint64(bit0Start + 16.0 * spb), sampleRate, baseTimeMs);
        f.spans.append(BusOverlaySpan{
            f.startTimeMs, syncEndMs,
            isCmdOrStsSync ? QStringLiteral("C/S") : QStringLiteral("DAT"),
            BusOverlayRole::Control
        });
        f.spans.append(BusOverlaySpan{
            syncEndMs, parityStartMs,
            wordKind == Mil1553WordKind::Data ? hex16 : f.idText,
            wordKind == Mil1553WordKind::Data ? BusOverlayRole::Data : BusOverlayRole::Address
        });
        f.spans.append(BusOverlaySpan{
            parityStartMs, f.endTimeMs,
            parityOk ? QStringLiteral("P:%1").arg(parityBit) : QStringLiteral("P:ERR"),
            (parityOk && manchErrors == 0) ? BusOverlayRole::Meta : BusOverlayRole::Error
        });

        res.frames.append(f);
        lastWordEndSample = wordEnd;

        // 跳过当前 20us 字覆盖的全部游程
        const int skipTarget = int(std::floor(wordEnd - 0.35 * spb));
        ++ri;
        while (ri < runs.size() && runs.at(ri).end <= skipTarget) ++ri;
    }
    closeOpenTxOnInterruption();

    res.summaryNote = QStringLiteral("MIL-STD-1553B (%1 Mbps)：%2 字，%3 处异常")
        .arg(cfg.bitrate / 1e6, 0, 'f', 2).arg(res.frames.size()).arg(res.totalErrorFrames());
    return res;
}

void synthesizeMil1553Waveform(const QVector<Mil1553WordSpec> &words,
                               int bitrate,
                               double sampleRate,
                               bool differential,
                               QVector<double> &outChA,
                               QVector<double> &outChB)
{
    outChA.clear();
    outChB.clear();
    if (bitrate <= 0 || sampleRate <= 0.0) return;

    const int halfBit = qMax(2, int(std::lround(sampleRate / (double(bitrate) * 2.0))));
    const int syncHalf = halfBit * 3; // 1.5 bit-times = 1.5 us @ 1 Mbps

    auto pushState = [&](qint8 st, int count) {
        const double va = differential ? (st > 0 ? 4.0 : (st < 0 ? -4.0 : 0.0))
                                       : (st > 0 ? 8.0 : (st < 0 ? -8.0 : 0.0));
        const double vb = differential ? -va : 0.0;
        for (int i = 0; i < count; ++i) {
            outChA.append(va);
            if (differential) outChB.append(vb);
        }
    };

    pushState(0, halfBit * 16);
    for (const auto &w : words) {
        const bool isCmdSts = (w.kind == Mil1553WordKind::Command || w.kind == Mil1553WordKind::Status);
        pushState(isCmdSts ? 1 : -1, syncHalf);
        pushState(isCmdSts ? -1 : 1, syncHalf);

        int ones = 0;
        for (int bit = 15; bit >= 0; --bit) {
            const bool b = ((w.payload16 >> bit) & 1u) != 0;
            if (b) ++ones;
            if (w.injectManchesterError && bit == 8) {
                // 故意取消半位跳变制造曼彻斯特错
                pushState(1, halfBit * 2);
            } else {
                pushState(b ? 1 : -1, halfBit);
                pushState(b ? -1 : 1, halfBit);
            }
        }
        bool parityBit = ((ones & 1) == 0); // 奇校验
        if (w.corruptParity) parityBit = !parityBit;
        pushState(parityBit ? 1 : -1, halfBit);
        pushState(parityBit ? -1 : 1, halfBit);

        if (w.gapAfterUs > 0.0) {
            const int gapSamples = qMax(1, int(std::lround(w.gapAfterUs * 1e-6 * sampleRate)));
            pushState(0, gapSamples);
        }
    }
    pushState(0, halfBit * 16);
}

// ============================================================================
// 紧凑 32B 外存记录打包与按需还原
// ============================================================================

CompactBusFrame packBusFrameToCompact(ProtocolBusKind bus, const BusDecodedFrame &f)
{
    CompactBusFrame cf{};
    cf.startSample = f.startSample;
    const quint64 span = (f.endSample > f.startSample) ? (f.endSample - f.startSample) : 1ULL;
    cf.spanSamples = quint32(qMin<quint64>(span, 0xFFFFFFFFULL));
    cf.primaryId = f.primaryId;
    cf.busKind = quint8(int(bus));
    if (f.hasError)
        cf.flags |= CompactBusFrame::FlagHasError;

    switch (bus) {
    case ProtocolBusKind::I2c: {
        if (f.isReadOrRtr) cf.subKind |= 0x01u;
        if (f.isExtended)  cf.subKind |= 0x02u;
        if (f.detailText.startsWith(QLatin1String("ReSTART"))) cf.subKind |= 0x04u;
        if (f.detailText.endsWith(QLatin1String("STOP")))      cf.subKind |= 0x08u;
        cf.totalDataLen = quint16(qMin(f.payloadValues.size(), 65535));
        for (int i = 0; i < qMin(8, f.payloadValues.size()); ++i)
            cf.data[i] = quint8(f.payloadValues.at(i) & 0xFFu);
        if (f.statusText.contains(QStringLiteral("地址位残缺"))) cf.errMask |= 0x01u;
        if (f.statusText.contains(QStringLiteral("地址NACK")))   cf.errMask |= 0x02u;
        if (f.statusText.contains(QStringLiteral("10b低字节")))  cf.errMask |= 0x04u;
        if (f.statusText.contains(QStringLiteral(" NACK")))      cf.errMask |= 0x08u;
        if (f.statusText.contains(QStringLiteral("残缺")) || f.statusText.contains(QStringLiteral("缺ACK")))
            cf.errMask |= 0x10u;
        break;
    }
    case ProtocolBusKind::Can: {
        if (f.isExtended)  cf.subKind |= 0x01u;
        if (f.isReadOrRtr) cf.subKind |= 0x02u;
        if (f.typeTag == QLatin1String("CAN ERR")) cf.subKind |= 0x04u;
        cf.totalDataLen = quint16(qMin(f.payloadValues.size(), 8));
        if (f.isReadOrRtr) {
            const int eq = f.dataText.indexOf(QLatin1String("DLC="));
            if (eq >= 0) cf.totalDataLen = quint16(f.dataText.mid(eq + 4, 1).toUInt());
        }
        for (int i = 0; i < qMin(8, f.payloadValues.size()); ++i)
            cf.data[i] = quint8(f.payloadValues.at(i) & 0xFFu);
        if (f.statusText.contains(QStringLiteral("CRC错")))    cf.errMask |= 0x01u;
        if (f.statusText.contains(QStringLiteral("界定符")))   cf.errMask |= 0x02u;
        if (f.statusText.contains(QStringLiteral("无ACK")))    cf.errMask |= 0x04u;
        if (f.statusText.contains(QStringLiteral("EOF错")))    cf.errMask |= 0x08u;
        if (f.statusText.contains(QStringLiteral("位填充")))   cf.errMask |= 0x10u;
        break;
    }
    case ProtocolBusKind::Arinc429: {
        if (f.idText == QLatin1String("INC")) {
            cf.errMask |= 0x02u;
            cf.totalDataLen = quint16(f.dataText.section(QLatin1Char(' '), 0, 0).toUInt());
        } else {
            cf.totalDataLen = 32;
            const quint32 sdi = f.payloadValues.value(0, 0);
            const quint32 d19 = f.payloadValues.value(1, 0);
            const quint32 ssm = f.payloadValues.value(2, 0);
            const quint32 par = f.payloadValues.value(3, 0);
            cf.data[0] = quint8(d19 & 0xFFu);
            cf.data[1] = quint8((d19 >> 8) & 0xFFu);
            cf.data[2] = quint8((d19 >> 16) & 0x07u);
            cf.data[4] = quint8(sdi & 0x03u);
            cf.data[5] = quint8(ssm & 0x03u);
            cf.data[6] = quint8(par & 0x01u);
            if (f.hasError) cf.errMask |= 0x01u;
        }
        break;
    }
    case ProtocolBusKind::Mil1553: {
        if (f.typeTag == QLatin1String("1553 CMD"))      cf.subKind = 0;
        else if (f.typeTag == QLatin1String("1553 STS")) cf.subKind = 2;
        else                                             cf.subKind = 1;
        cf.auxMeta = quint16(f.payloadValues.value(0, 0) & 0xFFFFu);
        cf.data[0] = quint8(f.payloadValues.value(1, 0) & 0x01u);
        quint16 rtResp01 = 0xFFFFu;
        const int rtPos = f.detailText.indexOf(QStringLiteral("RT响应="));
        if (rtPos >= 0) {
            const QString sub = f.detailText.mid(rtPos + 5).section(QStringLiteral("us"), 0, 0);
            bool ok = false;
            const double us = sub.toDouble(&ok);
            if (ok && us >= 0.0) rtResp01 = quint16(qBound(0, int(std::lround(us * 10.0)), 65534));
        }
        cf.data[2] = quint8(rtResp01 & 0xFFu);
        cf.data[3] = quint8((rtResp01 >> 8) & 0xFFu);
        if (f.statusText.contains(QStringLiteral("奇偶")))       cf.errMask |= 0x01u;
        if (f.statusText.contains(QStringLiteral("曼彻斯特")))   cf.errMask |= 0x02u;
        if (f.statusText.contains(QStringLiteral("响应超时")))   cf.errMask |= 0x04u;
        if (f.statusText.contains(QStringLiteral("响应过早")))   cf.errMask |= 0x08u;
        if (f.statusText.contains(QStringLiteral("字数不符")))   cf.errMask |= 0x10u;
        if (f.statusText.contains(QStringLiteral("无状态响应"))) cf.errMask |= 0x20u;
        break;
    }
    default:
        break;
    }
    return cf;
}

BusDecodedFrame unpackCompactBusFrame(const CompactBusFrame &cf,
                                      quint64 index,
                                      double sampleRate,
                                      double baseTimeMs,
                                      SerialDisplayRadix radix,
                                      quint32 formatFlags,
                                      const QString &dbcPath)
{
    BusDecodedFrame f;
    f.index = int(qMin<quint64>(index, 0x7FFFFFFFULL));
    f.startSample = cf.startSample;
    f.endSample = cf.endSample();
    f.startTimeMs = sampleToMs(f.startSample, sampleRate, baseTimeMs);
    f.endTimeMs = sampleToMs(f.endSample, sampleRate, baseTimeMs);
    f.primaryId = cf.primaryId;
    f.hasError = cf.hasError();

    const ProtocolBusKind bus = static_cast<ProtocolBusKind>(cf.busKind);
    switch (bus) {
    case ProtocolBusKind::I2c: {
        const bool isRead = (cf.subKind & 0x01u) != 0;
        const bool is10b  = (cf.subKind & 0x02u) != 0;
        const bool isSr   = (cf.subKind & 0x04u) != 0;
        const bool hasP   = (cf.subKind & 0x08u) != 0;
        const bool incRw  = (formatFlags & 1u) != 0;
        f.isReadOrRtr = isRead;
        f.isExtended = is10b;
        f.typeTag = isRead ? QStringLiteral("I2C RD") : QStringLiteral("I2C WR");
        if (is10b) {
            f.idText = QStringLiteral("%1(10b) %2")
                .arg(hexPrefixed(cf.primaryId, 3), isRead ? QStringLiteral("R") : QStringLiteral("W"));
        } else if (incRw) {
            const quint32 b0 = ((cf.primaryId & 0x7Fu) << 1) | (isRead ? 1u : 0u);
            f.idText = QStringLiteral("%1 %2")
                .arg(hexPrefixed(b0, 2), isRead ? QStringLiteral("R") : QStringLiteral("W"));
        } else {
            f.idText = QStringLiteral("%1 %2")
                .arg(hexPrefixed(cf.primaryId, 2), isRead ? QStringLiteral("R") : QStringLiteral("W"));
        }
        const int stored = qMin<int>(8, cf.totalDataLen);
        QStringList toks;
        for (int i = 0; i < stored; ++i) {
            f.payloadValues.append(cf.data[i]);
            toks << formatByteWithRadix(cf.data[i], radix);
        }
        if (cf.totalDataLen > 8)
            toks << QStringLiteral("…(+%1B)").arg(cf.totalDataLen - 8);
        f.dataText = toks.isEmpty() ? QStringLiteral("-") : toks.join(QLatin1Char(' '));
        f.detailText = QStringLiteral("%1 | Addr=%2 | Bytes=%3%4")
            .arg(isSr ? QStringLiteral("ReSTART") : QStringLiteral("START"), f.idText)
            .arg(cf.totalDataLen)
            .arg(hasP ? QStringLiteral(" | STOP") : QString());
        QStringList errs;
        if (cf.errMask & 0x01u) errs << QStringLiteral("地址位残缺");
        if (cf.errMask & 0x02u) errs << QStringLiteral("地址NACK");
        if (cf.errMask & 0x04u) errs << QStringLiteral("10b低字节异常");
        if (cf.errMask & 0x08u) errs << QStringLiteral("数据NACK");
        if (cf.errMask & 0x10u) errs << QStringLiteral("字节残缺");
        if (f.hasError && errs.isEmpty()) errs << QStringLiteral("异常");
        f.statusText = f.hasError ? errs.join(QStringLiteral("; ")) : QStringLiteral("OK");
        f.overlayShortText = toks.isEmpty() ? f.idText : QStringLiteral("%1: %2").arg(f.idText, toks.mid(0, 4).join(QLatin1Char(' ')));
        f.spans.append(BusOverlaySpan{f.startTimeMs, f.endTimeMs, f.overlayShortText,
                                      f.hasError ? BusOverlayRole::Error : BusOverlayRole::Data});
        break;
    }
    case ProtocolBusKind::Can: {
        const bool isExt = (cf.subKind & 0x01u) != 0;
        const bool isRtr = (cf.subKind & 0x02u) != 0;
        const bool isErr = (cf.subKind & 0x04u) != 0;
        f.isExtended = isExt;
        f.isReadOrRtr = isRtr;
        if (isErr) {
            f.typeTag = QStringLiteral("CAN ERR");
            f.idText = cf.primaryId > 0 ? (isExt ? hexPrefixed(cf.primaryId, 8) : hexPrefixed(cf.primaryId, 3)) : QStringLiteral("ERR");
            f.dataText = QStringLiteral("-");
            f.detailText = QStringLiteral("检测到 CAN 错误帧 / 位填充错误");
            f.statusText = QStringLiteral("位填充错误");
            f.overlayShortText = QStringLiteral("CAN ERR");
        } else {
            f.typeTag = isExt
                ? (isRtr ? QStringLiteral("CAN EXT RTR") : QStringLiteral("CAN EXT"))
                : (isRtr ? QStringLiteral("CAN STD RTR") : QStringLiteral("CAN STD"));
            f.idText = isExt ? hexPrefixed(cf.primaryId, 8) : hexPrefixed(cf.primaryId, 3);
            const int nBytes = isRtr ? 0 : qMin<int>(8, cf.totalDataLen);
            QStringList toks;
            for (int i = 0; i < nBytes; ++i) {
                f.payloadValues.append(cf.data[i]);
                toks << formatByteWithRadix(cf.data[i], radix);
            }
            f.dataText = isRtr ? QStringLiteral("RTR(DLC=%1)").arg(cf.totalDataLen)
                               : (toks.isEmpty() ? QStringLiteral("-") : toks.join(QLatin1Char(' ')));
            QStringList errs;
            if (cf.errMask & 0x01u) errs << QStringLiteral("CRC错");
            if (cf.errMask & 0x02u) errs << QStringLiteral("界定符错");
            if (cf.errMask & 0x04u) errs << QStringLiteral("无ACK");
            if (cf.errMask & 0x08u) errs << QStringLiteral("EOF错");
            if (cf.errMask & 0x10u) errs << QStringLiteral("位填充错误");
            if (f.hasError && errs.isEmpty()) errs << QStringLiteral("异常");
            f.statusText = f.hasError ? errs.join(QStringLiteral("; ")) : QStringLiteral("OK");
            f.detailText = QStringLiteral("ID=%1 %2 DLC=%3 %4")
                .arg(f.idText, isExt ? QStringLiteral("29b") : QStringLiteral("11b"))
                .arg(cf.totalDataLen)
                .arg(f.statusText);
            f.overlayShortText = QStringLiteral("%1 [%2]").arg(f.idText, toks.mid(0, 4).join(QLatin1Char(' ')));
            if ((formatFlags & 1u) != 0 && !dbcPath.isEmpty() && !isRtr) {
                if (const CanDbcDatabase *db = loadCachedDbc(dbcPath)) {
                    QString msgName;
                    const QString dbcStr = db->unpackFrameSignals(cf.primaryId, isExt, f.payloadValues, &msgName);
                    if (!dbcStr.isEmpty()) {
                        f.detailText += QStringLiteral(" | DBC: ") + dbcStr;
                        if (!msgName.isEmpty())
                            f.overlayShortText = QStringLiteral("%1(%2)").arg(msgName, f.idText);
                    }
                }
            }
        }
        f.spans.append(BusOverlaySpan{f.startTimeMs, f.endTimeMs, f.overlayShortText,
                                      f.hasError ? BusOverlayRole::Error : BusOverlayRole::Data});
        break;
    }
    case ProtocolBusKind::Arinc429: {
        f.typeTag = QStringLiteral("A429");
        if (cf.errMask & 0x02u) {
            f.idText = QStringLiteral("INC");
            f.dataText = QStringLiteral("%1 bits").arg(cf.totalDataLen);
            f.detailText = QStringLiteral("ARINC 429 残缺字（%1/32 位）").arg(cf.totalDataLen);
            f.statusText = QStringLiteral("字长残缺(%1b)").arg(cf.totalDataLen);
            f.overlayShortText = QStringLiteral("A429 INC(%1b)").arg(cf.totalDataLen);
        } else {
            const quint8 label = quint8(cf.primaryId & 0xFFu);
            const quint8 sdi = cf.data[4] & 0x03u;
            const quint32 d19 = quint32(cf.data[0]) | (quint32(cf.data[1]) << 8) | (quint32(cf.data[2] & 0x07u) << 16);
            const quint8 ssm = cf.data[5] & 0x03u;
            const quint8 par = cf.data[6] & 0x01u;
            const QString labelOct = QStringLiteral("%1").arg(label, 3, 8, QLatin1Char('0'));
            f.payloadValues = {sdi, d19, ssm, par};
            f.idText = QStringLiteral("L%1 (SDI=%2)").arg(labelOct).arg(sdi);
            f.dataText = formatUintWithRadix(d19, 19, radix);
            f.statusText = f.hasError ? QStringLiteral("奇偶校验错") : QStringLiteral("OK");
            f.detailText = QStringLiteral("Label=%1(oct)/%2 | SDI=%3 | Data=%4 | SSM=%5 | P=%6(%7)")
                .arg(labelOct, hexPrefixed(label, 2)).arg(sdi).arg(f.dataText).arg(ssm).arg(par)
                .arg(f.hasError ? QStringLiteral("ERR") : QStringLiteral("OK"));
            if ((formatFlags & 1u) != 0) {
                const QString eng = formatArinc429Engineering(label, d19, ssm);
                if (!eng.isEmpty()) f.detailText += QStringLiteral(" | ") + eng;
            }
            f.overlayShortText = QStringLiteral("L%1: %2 SSM=%3").arg(labelOct, f.dataText).arg(ssm);
        }
        f.spans.append(BusOverlaySpan{f.startTimeMs, f.endTimeMs, f.overlayShortText,
                                      f.hasError ? BusOverlayRole::Error : BusOverlayRole::Data});
        break;
    }
    case ProtocolBusKind::Mil1553:
    default: {
        const quint16 payload16 = cf.auxMeta;
        const quint8 par = cf.data[0] & 0x01u;
        const quint16 rtResp01 = quint16(cf.data[2]) | (quint16(cf.data[3]) << 8);
        f.payloadValues = {payload16, par};
        const QString hex16 = formatUintWithRadix(payload16, 16, radix);
        if (cf.subKind == 0) {
            const quint8 rt = quint8((payload16 >> 11) & 0x1Fu);
            const bool tr = ((payload16 >> 10) & 1u) != 0;
            const quint8 sa = quint8((payload16 >> 5) & 0x1Fu);
            const quint8 wcRaw = quint8(payload16 & 0x1Fu);
            const int wc = (wcRaw == 0) ? 32 : int(wcRaw);
            f.isReadOrRtr = tr;
            f.typeTag = QStringLiteral("1553 CMD");
            f.idText = QStringLiteral("RT%1 %2 SA%3").arg(rt).arg(tr ? QStringLiteral("T") : QStringLiteral("R")).arg(sa);
            f.dataText = QStringLiteral("WC=%1 (%2)").arg(wc).arg(hex16);
            f.detailText = QStringLiteral("CMD: RT=%1 T/R=%2 SA=%3 WC=%4 Raw=%5 P=%6")
                .arg(rt).arg(tr ? 1 : 0).arg(sa).arg(wc).arg(hex16).arg(par);
            f.overlayShortText = QStringLiteral("CMD RT%1 %2 SA%3 WC%4").arg(rt).arg(tr ? QStringLiteral("T") : QStringLiteral("R")).arg(sa).arg(wc);
        } else if (cf.subKind == 2) {
            const quint8 rt = quint8((payload16 >> 11) & 0x1Fu);
            const bool msgErr = ((payload16 >> 10) & 1u) != 0;
            const bool busy   = ((payload16 >> 3) & 1u) != 0;
            const bool tf     = (payload16 & 1u) != 0;
            f.typeTag = QStringLiteral("1553 STS");
            f.idText = QStringLiteral("RT%1 STS").arg(rt);
            f.dataText = hex16;
            f.detailText = QStringLiteral("STS: RT=%1 ME=%2 BUSY=%3 TF=%4 Raw=%5 P=%6")
                .arg(rt).arg(msgErr ? 1 : 0).arg(busy ? 1 : 0).arg(tf ? 1 : 0).arg(hex16).arg(par);
            if (rtResp01 != 0xFFFFu)
                f.detailText += QStringLiteral(" | RT响应=%1us").arg(double(rtResp01) * 0.1, 0, 'f', 1);
            f.overlayShortText = QStringLiteral("STS RT%1 %2").arg(rt).arg(hex16);
        } else {
            f.typeTag = QStringLiteral("1553 DATA");
            f.idText = QStringLiteral("DATA");
            f.dataText = hex16;
            f.detailText = QStringLiteral("DATA: %1 P=%2").arg(hex16).arg(par);
            f.overlayShortText = QStringLiteral("DATA %1").arg(hex16);
        }
        QStringList errs;
        if (cf.errMask & 0x02u) errs << QStringLiteral("曼彻斯特错");
        if (cf.errMask & 0x01u) errs << QStringLiteral("奇偶校验错");
        if (cf.errMask & 0x04u) errs << QStringLiteral("RT响应超时");
        if (cf.errMask & 0x08u) errs << QStringLiteral("RT响应过早");
        if (cf.errMask & 0x10u) errs << QStringLiteral("字数不符");
        if (cf.errMask & 0x20u) errs << QStringLiteral("RT无状态响应");
        if (f.hasError && errs.isEmpty()) errs << QStringLiteral("异常");
        f.statusText = f.hasError ? errs.join(QStringLiteral("; ")) : QStringLiteral("OK");
        f.spans.append(BusOverlaySpan{f.startTimeMs, f.endTimeMs, f.overlayShortText,
                                      f.hasError ? BusOverlayRole::Error : BusOverlayRole::Data});
        break;
    }
    }
    return f;
}

} // namespace BusProtocolDecoders

BusDecodedFrame BusDecodeResult::frameAt(quint64 idx) const
{
    if (store) {
        CompactBusFrame cf{};
        if (!store->readFrame(idx, cf))
            return BusDecodedFrame{};
        return BusProtocolDecoders::unpackCompactBusFrame(
            cf, idx, store->sampleRate(), store->baseTimeMs(),
            static_cast<SerialDisplayRadix>(store->radix()),
            store->formatFlags(), store->dbcPath());
    }
    if (idx < quint64(frames.size()))
        return frames.at(int(idx));
    return BusDecodedFrame{};
}

quint64 BusDecodeResult::lowerBoundFrameByTime(double timeMs) const
{
    if (store)
        return store->lowerBoundFrameByTime(timeMs);
    quint64 lo = 0, hi = quint64(frames.size());
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        if (frames.at(int(mid)).startTimeMs < timeMs) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}
