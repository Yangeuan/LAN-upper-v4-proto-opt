#include "smb_record_reader.h"
#include "protocol_panel.h"
#include "scope_thread_pools.h"

#include <QAction>
#include <QApplication>
#include <QBrush>
#include <QButtonGroup>
#include <QCursor>
#include <QDateTime>
#include <QFileDialog>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QProgressDialog>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QStringList>
#include <QVBoxLayout>
#include <QtConcurrentRun>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace {

constexpr quint64 kSyncFilterThreshold = 20000ULL;
constexpr quint64 kAsyncExportThreshold = 50000ULL;

QString segBtnStyle(size_t idx, size_t cnt)
{
    QString radius;
    if (cnt > 1) {
        if (idx == 0)
            radius = QStringLiteral("border-top-left-radius:2px; border-bottom-left-radius:2px; border-right:none;");
        else if (idx == cnt - 1)
            radius = QStringLiteral("border-top-right-radius:2px; border-bottom-right-radius:2px; border-left:none;");
        else
            radius = QStringLiteral("border-radius:0px;");
    } else {
        radius = QStringLiteral("border-radius:2px;");
    }
    return QStringLiteral(
        "QPushButton { background:#141C28; color:#9EB2C7; border:1px solid #35475E;"
        " padding:1px 7px; font-size:11px; min-height:19px; %1 }"
        "QPushButton:hover { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:checked { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; font-weight:bold; }")
        .arg(radius);
}

QString formatTimestampMs(double ms, qint64 baseEpochNs = -1)
{
    if (baseEpochNs >= 0) return formatDisplayEpochNsClock(baseEpochNs + std::llround(ms * 1e6), 9, true);
    const double absMs = qAbs(ms);
    if (absMs >= 1000.0)
        return QStringLiteral("%1 s").arg(ms / 1000.0, 0, 'f', 6);
    if (absMs > 0.0 && absMs < 0.001)
        return QStringLiteral("%1 ns").arg(ms * 1e6, 0, 'f', 1);
    if (absMs < 1.0 && absMs > 0.0)
        return QStringLiteral("%1 µs").arg(ms * 1000.0, 0, 'f', 2);
    return QStringLiteral("%1 ms").arg(ms, 0, 'f', 4);
}

QByteArray csvEscapeUtf8(const QString &text)
{
    QByteArray b = text.toUtf8();
    if (b.indexOf('"') >= 0)
        b.replace("\"", "\"\"");
    return b;
}

// 栈上零分配快速单字节/单字匹配（供后台数百万行筛选使用）
bool matchSerialCompactFrame(const CompactSerialFrame &cf, int dataBits, const QByteArray &needleUpper)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    char hexBuf[6];
    int hexLen = 0;
    if (dataBits > 8) {
        hexBuf[hexLen++] = kHex[(cf.value >> 8) & 0xFu];
        hexBuf[hexLen++] = kHex[(cf.value >> 4) & 0xFu];
        hexBuf[hexLen++] = kHex[cf.value & 0xFu];
    } else {
        hexBuf[hexLen++] = kHex[(cf.value >> 4) & 0xFu];
        hexBuf[hexLen++] = kHex[cf.value & 0xFu];
    }
    hexBuf[hexLen] = '\0';
    if (QByteArray::fromRawData(hexBuf, hexLen).contains(needleUpper))
        return true;

    const quint8 ch = static_cast<quint8>(cf.value & 0xFFu);
    char ascBuf[4];
    int ascLen = 0;
    if (ch >= 0x20 && ch <= 0x7E) {
        char c = char(ch);
        if (c >= 'a' && c <= 'z') c = char(c - ('a' - 'A'));
        ascBuf[ascLen++] = c;
    } else if (ch == '\r') { ascBuf[0] = '\\'; ascBuf[1] = 'R'; ascLen = 2; }
    else if (ch == '\n')   { ascBuf[0] = '\\'; ascBuf[1] = 'N'; ascLen = 2; }
    else if (ch == '\t')   { ascBuf[0] = '\\'; ascBuf[1] = 'T'; ascLen = 2; }
    else                   { ascBuf[0] = '.'; ascLen = 1; }
    return QByteArray::fromRawData(ascBuf, ascLen).contains(needleUpper);
}

bool matchSpiCompactWord(const CompactSpiWord &cw, const SpiDecoderConfig &cfg,
                         const QString &needle, const QByteArray &needleUpper, bool pureAsciiNeedle)
{
    const int bits = (cw.bitCount > 0) ? int(cw.bitCount) : cfg.wordBits;
    const int digits = qBound(1, (bits + 3) / 4, 8);
    static constexpr char kHex[] = "0123456789ABCDEF";

    auto hexContains = [&](quint32 val) -> bool {
        char buf[12];
        for (int i = digits - 1; i >= 0; --i) {
            buf[i] = kHex[val & 0xFu];
            val >>= 4;
        }
        return QByteArray::fromRawData(buf, digits).contains(needleUpper);
    };

    if (pureAsciiNeedle) {
        if (cw.hasMosi() && hexContains(cw.mosiValue)) return true;
        if (cw.hasMiso() && hexContains(cw.misoValue)) return true;
        if (cfg.radix == SerialDisplayRadix::Hex && needleUpper.size() <= 4) {
            // 检查 ASCII 字符
            auto asciiMatch = [&](quint32 val) -> bool {
                const quint8 b = static_cast<quint8>(val & 0xFFu);
                if (b >= 0x20 && b <= 0x7E) {
                    char c = char(b);
                    if (c >= 'a' && c <= 'z') c = char(c - ('a' - 'A'));
                    return needleUpper.size() == 1 && needleUpper.at(0) == c;
                }
                return false;
            };
            if (cw.hasMosi() && asciiMatch(cw.mosiValue)) return true;
            if (cw.hasMiso() && asciiMatch(cw.misoValue)) return true;
        }
    }

    // 兜底：非 Hex 进制或含中文状态（如"错误"/"残缺"/"毛刺"）
    if (cfg.radix != SerialDisplayRadix::Hex) {
        if (cw.hasMosi() && SpiDecoder::formatValue(cw.mosiValue, cfg.radix, bits).contains(needle, Qt::CaseInsensitive))
            return true;
        if (cw.hasMiso() && SpiDecoder::formatValue(cw.misoValue, cfg.radix, bits).contains(needle, Qt::CaseInsensitive))
            return true;
    }
    if (!pureAsciiNeedle) {
        SpiDecodedWord tmp;
        tmp.hasMosi = cw.hasMosi();
        tmp.mosiValue = cw.mosiValue;
        tmp.hasMiso = cw.hasMiso();
        tmp.misoValue = cw.misoValue;
        tmp.bitCount = bits;
        tmp.incompleteWord = cw.incompleteWord();
        tmp.clkGlitchWarning = cw.clkGlitchWarning();
        if (tmp.statusText().contains(needle, Qt::CaseInsensitive))
            return true;
    }
    return false;
}

bool runFilterSyncOrAsyncSerial(
    const SerialDecoderConfig &cfg,
    const SerialDecodeResult &res,
    bool packetView,
    int busFilter,
    bool errorsOnly,
    const QString &filter,
    QVector<quint64> &outMatched,
    bool &outTruncated,
    const std::atomic_bool *cancel = nullptr)
{
    outMatched.clear();
    outTruncated = false;

    auto matchBus = [busFilter](int busId) -> bool {
        if (busFilter == 1) return busId == 0;
        if (busFilter == 2) return busId == 1;
        return true;
    };

    const bool hasFilter = !filter.isEmpty();
    const QByteArray needleUpper = filter.toUpper().toUtf8();
    const quint64 total = packetView ? res.packetCount() : res.frameCount();
    outMatched.reserve(int(qMin<quint64>(total, 65536ULL)));

    if (packetView) {
        for (quint64 i = 0; i < total; ++i) {
            if ((i & 0x3FFULL) == 0 && cancel && cancel->load(std::memory_order_relaxed))
                return false;
            const SerialDecodedPacket p = res.packetHeaderAt(i);
            if (!matchBus(p.busId)) continue;
            bool mbCrcErr = false;
            const QString mbStr = (cfg.decodeModbusRtu && (errorsOnly || hasFilter))
                ? res.formatPacketModbus(i, &mbCrcErr)
                : QString();
            if (errorsOnly && p.errorCount == 0 && !mbCrcErr) continue;
            if (hasFilter) {
                const QString hexStr = res.formatPacketHex(i, cfg.dataBits, 4096);
                const QString ascStr = res.formatPacketAscii(i, 4096);
                if (!hexStr.contains(filter, Qt::CaseInsensitive) &&
                    !ascStr.contains(filter, Qt::CaseInsensitive) &&
                    !p.statusText.contains(filter, Qt::CaseInsensitive) &&
                    !(cfg.decodeModbusRtu && mbStr.contains(filter, Qt::CaseInsensitive)))
                    continue;
            }
            if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
                outTruncated = true;
                break;
            }
            outMatched.append(i);
        }
        return true;
    }

    if (res.store) {
        std::vector<CompactSerialFrame> chunk(4096);
        quint64 off = 0;
        while (off < total) {
            if (cancel && cancel->load(std::memory_order_relaxed)) return false;
            const quint64 want = std::min<quint64>(chunk.size(), total - off);
            const quint64 got = res.store->readFrames(off, want, chunk.data());
            if (got == 0) break;
            for (quint64 k = 0; k < got; ++k) {
                const auto &cf = chunk[size_t(k)];
                if (!matchBus(int(cf.busId))) continue;
                if (errorsOnly && !cf.hasError()) continue;
                if (hasFilter && !matchSerialCompactFrame(cf, cfg.dataBits, needleUpper))
                    continue;
                if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
                    outTruncated = true;
                    return true;
                }
                outMatched.append(off + k);
            }
            off += got;
        }
        return true;
    }

    for (quint64 i = 0; i < total; ++i) {
        if ((i & 0xFFFULL) == 0 && cancel && cancel->load(std::memory_order_relaxed))
            return false;
        const auto &f = res.frames.at(int(i));
        if (!matchBus(f.busId)) continue;
        if (errorsOnly && !f.hasError()) continue;
        if (hasFilter) {
            const QString hexStr = f.formatValue(SerialDisplayRadix::Hex, cfg.dataBits);
            const QString ascStr = f.asciiChar();
            if (!hexStr.contains(filter, Qt::CaseInsensitive) &&
                !ascStr.contains(filter, Qt::CaseInsensitive))
                continue;
        }
        if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
            outTruncated = true;
            break;
        }
        outMatched.append(i);
    }
    return true;
}

bool runFilterSyncOrAsyncSpi(
    const SpiDecoderConfig &cfg,
    const SpiDecodeResult &res,
    bool packetView,
    bool errorsOnly,
    const QString &filter,
    QVector<quint64> &outMatched,
    bool &outTruncated,
    const std::atomic_bool *cancel = nullptr)
{
    outMatched.clear();
    outTruncated = false;

    const bool hasFilter = !filter.isEmpty();
    const bool checkRadix = (cfg.radix != SerialDisplayRadix::Hex);
    const QByteArray needleUpper = filter.toUpper().toUtf8();
    bool pureAsciiNeedle = true;
    for (int i = 0; i < filter.size(); ++i) {
        if (filter.at(i).unicode() >= 0x80) {
            pureAsciiNeedle = false;
            break;
        }
    }

    const quint64 total = packetView ? res.transactionCount() : res.wordCount();
    outMatched.reserve(int(qMin<quint64>(total, 65536ULL)));

    if (packetView) {
        for (quint64 i = 0; i < total; ++i) {
            if ((i & 0x3FFULL) == 0 && cancel && cancel->load(std::memory_order_relaxed))
                return false;
            const SpiDecodedTransaction tx = res.transactionHeaderAt(i);
            if (errorsOnly && !tx.hasError()) continue;
            if (hasFilter) {
                const QString mosiHex = cfg.hasMosi() ? res.formatTxData(i, true, SerialDisplayRadix::Hex, cfg.wordBits, 4096) : QString();
                const QString misoHex = cfg.hasMiso() ? res.formatTxData(i, false, SerialDisplayRadix::Hex, cfg.wordBits, 4096) : QString();
                const QString asc = res.formatTxAscii(i, cfg.hasMosi(), cfg.hasMiso(), cfg.wordBits, 4096);
                bool hit = (cfg.hasMosi() && mosiHex.contains(filter, Qt::CaseInsensitive)) ||
                           (cfg.hasMiso() && misoHex.contains(filter, Qt::CaseInsensitive)) ||
                           asc.contains(filter, Qt::CaseInsensitive) ||
                           tx.statusText.contains(filter, Qt::CaseInsensitive);
                if (!hit && checkRadix) {
                    if (cfg.hasMosi() && res.formatTxData(i, true, cfg.radix, cfg.wordBits, 4096).contains(filter, Qt::CaseInsensitive))
                        hit = true;
                    else if (cfg.hasMiso() && res.formatTxData(i, false, cfg.radix, cfg.wordBits, 4096).contains(filter, Qt::CaseInsensitive))
                        hit = true;
                }
                if (!hit) continue;
            }
            if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
                outTruncated = true;
                break;
            }
            outMatched.append(i);
        }
        return true;
    }

    if (res.store) {
        std::vector<CompactSpiWord> chunk(4096);
        quint64 off = 0;
        while (off < total) {
            if (cancel && cancel->load(std::memory_order_relaxed)) return false;
            const quint64 want = std::min<quint64>(chunk.size(), total - off);
            const quint64 got = res.store->readWords(off, want, chunk.data());
            if (got == 0) break;
            for (quint64 k = 0; k < got; ++k) {
                const auto &cw = chunk[size_t(k)];
                if (errorsOnly && !cw.hasError()) continue;
                if (hasFilter && !matchSpiCompactWord(cw, cfg, filter, needleUpper, pureAsciiNeedle))
                    continue;
                if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
                    outTruncated = true;
                    return true;
                }
                outMatched.append(off + k);
            }
            off += got;
        }
        return true;
    }

    for (quint64 i = 0; i < total; ++i) {
        if ((i & 0xFFFULL) == 0 && cancel && cancel->load(std::memory_order_relaxed))
            return false;
        const auto &w = res.words.at(int(i));
        if (errorsOnly && !w.hasError()) continue;
        if (hasFilter) {
            const bool hit =
                (w.hasMosi && w.formatMosi(SerialDisplayRadix::Hex, cfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                (w.hasMiso && w.formatMiso(SerialDisplayRadix::Hex, cfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                (checkRadix && w.hasMosi && w.formatMosi(cfg.radix, cfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                (checkRadix && w.hasMiso && w.formatMiso(cfg.radix, cfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                w.asciiPairText(cfg.wordBits).contains(filter, Qt::CaseInsensitive) ||
                w.statusText().contains(filter, Qt::CaseInsensitive);
            if (!hit) continue;
        }
        if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
            outTruncated = true;
            break;
        }
        outMatched.append(i);
    }
    return true;
}

bool runFilterSyncOrAsyncBus(
    const BusDecodeResult &res,
    bool errorsOnly,
    const QString &filter,
    QVector<quint64> &outMatched,
    bool &outTruncated,
    const std::atomic_bool *cancel = nullptr)
{
    outMatched.clear();
    outTruncated = false;

    const bool hasFilter = !filter.isEmpty();
    const quint64 total = res.frameCount();
    outMatched.reserve(int(qMin<quint64>(total, 65536ULL)));

    if (res.store && errorsOnly && !hasFilter) {
        std::vector<CompactBusFrame> chunk(64);
        for (quint64 blk = 0; blk < total; blk += 64ULL) {
            if ((blk & 0x3FFFULL) == 0 && cancel && cancel->load(std::memory_order_relaxed))
                return false;
            const quint64 blkEnd = std::min<quint64>(total, blk + 64ULL);
            if (!res.store->anyErrorInRange(blk, blkEnd))
                continue;
            const quint64 got = res.store->readFrames(blk, blkEnd - blk, chunk.data());
            for (quint64 k = 0; k < got; ++k) {
                if (!chunk[size_t(k)].hasError()) continue;
                if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
                    outTruncated = true;
                    return true;
                }
                outMatched.append(blk + k);
            }
        }
        return true;
    }

    for (quint64 i = 0; i < total; ) {
        if ((i & 0x3FFULL) == 0 && cancel && cancel->load(std::memory_order_relaxed))
            return false;
        if (res.store && errorsOnly && (i & 63ULL) == 0) {
            const quint64 blkEnd = std::min<quint64>(total, i + 64ULL);
            if (!res.store->anyErrorInRange(i, blkEnd)) {
                i = blkEnd;
                continue;
            }
        }
        const BusDecodedFrame f = res.frameAt(i);
        if (errorsOnly && !f.hasError) {
            ++i;
            continue;
        }
        if (hasFilter) {
            if (!f.typeTag.contains(filter, Qt::CaseInsensitive) &&
                !f.idText.contains(filter, Qt::CaseInsensitive) &&
                !f.dataText.contains(filter, Qt::CaseInsensitive) &&
                !f.detailText.contains(filter, Qt::CaseInsensitive) &&
                !f.statusText.contains(filter, Qt::CaseInsensitive)) {
                ++i;
                continue;
            }
        }
        if (outMatched.size() >= ProtocolTableModel::kMaxFilteredRows) {
            outTruncated = true;
            break;
        }
        outMatched.append(i);
        ++i;
    }
    return true;
}

enum class CsvExportMode {
    All = 0,
    FilteredIndices = 1,
    ErrorsOnly = 2
};

bool exportCsvSnapshotToFile(
    ProtocolBusKind activeBus,
    bool packetView,
    qint64 baseEpochNs,
    const SerialDecoderConfig &serCfg,
    const SerialDecodeResult &serRes,
    const SpiDecoderConfig &spiCfg,
    const SpiDecodeResult &spiRes,
    const QString &path,
    CsvExportMode mode,
    const QVector<quint64> &filteredIndices,
    QString *errOut,
    const std::atomic_bool *cancel,
    const std::function<void(int percent)> &onProgress)
{
    if (path.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("输出路径为空");
        return false;
    }

    const QByteArray utcHeader = (baseEpochNs < 0)
        ? QByteArray() : QByteArray(",StartTime_ms,Start_UTC_ISO");
    auto appendUtc = [&](QByteArray &out, double ms) {
        if (baseEpochNs < 0) return;
        out.append(',');
        out.append(QByteArray::number(ms, 'f', 9));
        out.append(',');
        out.append(formatUtcEpochNsIso(baseEpochNs + std::llround(ms * 1e6)).toUtf8());
    };

    QByteArray writeBuf;
    writeBuf.reserve(262144);
    auto flushBuf = [&](QSaveFile &f) -> bool {
        if (writeBuf.isEmpty()) return true;
        const bool ok = (f.write(writeBuf) == writeBuf.size());
        writeBuf.clear();
        return ok;
    };

    if (mode == CsvExportMode::FilteredIndices && filteredIndices.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("当前筛选条件下无匹配数据可导出");
        return false;
    }

    if (activeBus == ProtocolBusKind::Spi) {
        if (!spiRes.hasAnyWords()) {
            if (errOut) *errOut = QStringLiteral("无 SPI 解码数据可导出");
            return false;
        }
        if (mode == CsvExportMode::ErrorsOnly && spiRes.totalErrorWordCount() == 0) {
            if (errOut) *errOut = QStringLiteral("当前 SPI 解码结果中无异常记录可导出");
            return false;
        }
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly)) {
            if (errOut) *errOut = file.errorString();
            return false;
        }
        writeBuf.append("\xEF\xBB\xBF");
        const quint64 nTxs = spiRes.transactionCount();
        const quint64 nWords = spiRes.wordCount();
        int lastPct = -1;
        quint64 writtenRows = 0;

        auto appendSpiTxRow = [&](quint64 i) -> bool {
            const SpiDecodedTransaction tx = spiRes.transactionHeaderAt(i);
            const QString mosiStr = spiCfg.hasMosi()
                ? spiRes.formatTxData(i, true, SerialDisplayRadix::Hex, spiCfg.wordBits, 0)
                : QStringLiteral("-");
            const QString misoStr = spiCfg.hasMiso()
                ? spiRes.formatTxData(i, false, SerialDisplayRadix::Hex, spiCfg.wordBits, 0)
                : QStringLiteral("-");
            const QString ascStr = spiRes.formatTxAscii(i, spiCfg.hasMosi(), spiCfg.hasMiso(), spiCfg.wordBits, 0);
            writeBuf.append(QByteArray::number(i + 1ULL));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(tx.startSample));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(tx.endSample));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(tx.startTimeMs, 'f', 9));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(tx.endTimeMs, 'f', 9));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(tx.wordCount));
            writeBuf.append(",\"");
            writeBuf.append(csvEscapeUtf8(mosiStr));
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(misoStr));
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(ascStr));
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(tx.statusText));
            writeBuf.append('"');
            appendUtc(writeBuf, tx.startTimeMs);
            writeBuf.append('\n');
            ++writtenRows;
            if (writeBuf.size() >= 245760 && !flushBuf(file)) {
                if (errOut) *errOut = file.errorString();
                return false;
            }
            return true;
        };

        auto appendSpiWordRow = [&](quint64 i, const SpiDecodedWord &w) -> bool {
            const QString mosiStr = w.hasMosi
                ? w.formatMosi(spiCfg.radix, spiCfg.wordBits) : QStringLiteral("-");
            const QString misoStr = w.hasMiso
                ? w.formatMiso(spiCfg.radix, spiCfg.wordBits) : QStringLiteral("-");
            writeBuf.append(QByteArray::number(i + 1ULL));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(w.transactionId + 1));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(w.startSample));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(w.endSample));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(w.startTimeMs, 'f', 9));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(w.endTimeMs, 'f', 9));
            writeBuf.append(',');
            writeBuf.append(QByteArray::number(w.bitCount));
            writeBuf.append(",\"");
            writeBuf.append(csvEscapeUtf8(mosiStr));
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(misoStr));
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(w.asciiPairText(spiCfg.wordBits)));
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(w.statusText()));
            writeBuf.append('"');
            appendUtc(writeBuf, w.startTimeMs);
            writeBuf.append('\n');
            ++writtenRows;
            if (writeBuf.size() >= 245760 && !flushBuf(file)) {
                if (errOut) *errOut = file.errorString();
                return false;
            }
            return true;
        };

        if (packetView && nTxs > 0) {
            writeBuf.append(QStringLiteral("序号,起始样本,结束样本,起始时间(ms),结束时间(ms),字数,MOSI,MISO,ASCII,状态").toUtf8());
            writeBuf.append(utcHeader);
            writeBuf.append('\n');
            if (mode == CsvExportMode::FilteredIndices) {
                const quint64 nSel = quint64(filteredIndices.size());
                for (quint64 pos = 0; pos < nSel; ++pos) {
                    if ((pos & 0x3FFULL) == 0) {
                        if (cancel && cancel->load(std::memory_order_relaxed)) {
                            file.cancelWriting();
                            if (errOut) *errOut = QStringLiteral("已取消导出");
                            return false;
                        }
                        if (onProgress) {
                            const int pct = int((pos * 100ULL) / qMax<quint64>(1ULL, nSel));
                            if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                        }
                    }
                    const quint64 idx = filteredIndices.at(int(pos));
                    if (idx < nTxs && !appendSpiTxRow(idx)) return false;
                }
            } else if (mode == CsvExportMode::ErrorsOnly) {
                for (quint64 blk = 0; blk < nTxs; blk += 64ULL) {
                    if ((blk & 0x3FFULL) == 0) {
                        if (cancel && cancel->load(std::memory_order_relaxed)) {
                            file.cancelWriting();
                            if (errOut) *errOut = QStringLiteral("已取消导出");
                            return false;
                        }
                        if (onProgress) {
                            const int pct = int((blk * 100ULL) / qMax<quint64>(1ULL, nTxs));
                            if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                        }
                    }
                    const quint64 blkEnd = std::min<quint64>(nTxs, blk + 64ULL);
                    if (spiRes.store && !spiRes.store->anyTxErrorInRange(blk, blkEnd))
                        continue;
                    for (quint64 i = blk; i < blkEnd; ++i) {
                        const SpiDecodedTransaction tx = spiRes.transactionHeaderAt(i);
                        if (!tx.hasError()) continue;
                        if (!appendSpiTxRow(i)) return false;
                    }
                }
            } else {
                for (quint64 i = 0; i < nTxs; ++i) {
                    if ((i & 0x3FFULL) == 0) {
                        if (cancel && cancel->load(std::memory_order_relaxed)) {
                            file.cancelWriting();
                            if (errOut) *errOut = QStringLiteral("已取消导出");
                            return false;
                        }
                        if (onProgress) {
                            const int pct = int((i * 100ULL) / qMax<quint64>(1ULL, nTxs));
                            if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                        }
                    }
                    if (!appendSpiTxRow(i)) return false;
                }
            }
        } else {
            writeBuf.append(QStringLiteral("序号,事务#,起始样本,结束样本,起始时间(ms),结束时间(ms),位宽,MOSI,MISO,ASCII,状态").toUtf8());
            writeBuf.append(utcHeader);
            writeBuf.append('\n');
            if (mode == CsvExportMode::FilteredIndices) {
                const quint64 nSel = quint64(filteredIndices.size());
                for (quint64 pos = 0; pos < nSel; ++pos) {
                    if ((pos & 0x7FFULL) == 0) {
                        if (cancel && cancel->load(std::memory_order_relaxed)) {
                            file.cancelWriting();
                            if (errOut) *errOut = QStringLiteral("已取消导出");
                            return false;
                        }
                        if (onProgress) {
                            const int pct = int((pos * 100ULL) / qMax<quint64>(1ULL, nSel));
                            if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                        }
                    }
                    const quint64 idx = filteredIndices.at(int(pos));
                    if (idx < nWords) {
                        const SpiDecodedWord w = spiRes.wordAt(idx);
                        if (!appendSpiWordRow(idx, w)) return false;
                    }
                }
            } else if (mode == CsvExportMode::ErrorsOnly && spiRes.store) {
                std::vector<CompactSpiWord> chunk(4096);
                quint64 off = 0;
                while (off < nWords) {
                    if (cancel && cancel->load(std::memory_order_relaxed)) {
                        file.cancelWriting();
                        if (errOut) *errOut = QStringLiteral("已取消导出");
                        return false;
                    }
                    if (onProgress) {
                        const int pct = int((off * 100ULL) / qMax<quint64>(1ULL, nWords));
                        if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                    }
                    const quint64 got = spiRes.store->readWords(off, std::min<quint64>(4096ULL, nWords - off), chunk.data());
                    if (got == 0) break;
                    for (quint64 k = 0; k < got; ++k) {
                        if (!chunk[size_t(k)].hasError()) continue;
                        const SpiDecodedWord w = spiRes.wordAt(off + k);
                        if (!appendSpiWordRow(off + k, w)) return false;
                    }
                    off += got;
                }
            } else {
                for (quint64 i = 0; i < nWords; ++i) {
                    if ((i & 0x7FFULL) == 0) {
                        if (cancel && cancel->load(std::memory_order_relaxed)) {
                            file.cancelWriting();
                            if (errOut) *errOut = QStringLiteral("已取消导出");
                            return false;
                        }
                        if (onProgress) {
                            const int pct = int((i * 100ULL) / qMax<quint64>(1ULL, nWords));
                            if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                        }
                    }
                    const SpiDecodedWord w = spiRes.wordAt(i);
                    if (mode == CsvExportMode::ErrorsOnly && !w.hasError()) continue;
                    if (!appendSpiWordRow(i, w)) return false;
                }
            }
        }
        if (writtenRows == 0 && mode != CsvExportMode::All) {
            file.cancelWriting();
            if (errOut) *errOut = QStringLiteral("当前条件下无匹配的 SPI 记录可导出");
            return false;
        }
        if (!flushBuf(file) || !file.commit()) {
            if (errOut) *errOut = file.errorString();
            return false;
        }
        if (onProgress) onProgress(100);
        return true;
    }

    if (!serRes.hasAnyFrames()) {
        if (errOut) *errOut = QStringLiteral("无串口解码数据可导出");
        return false;
    }
    if (mode == CsvExportMode::ErrorsOnly && serRes.totalErrorFrameCount() == 0) {
        if (errOut) *errOut = QStringLiteral("当前串口解码结果中无异常记录可导出");
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    writeBuf.append("\xEF\xBB\xBF");
    const quint64 nPkts = serRes.packetCount();
    const quint64 nFrames = serRes.frameCount();
    int lastPct = -1;
    quint64 writtenRows = 0;

    auto appendSerialPktRow = [&](quint64 i) -> bool {
        const SerialDecodedPacket p = serRes.packetHeaderAt(i);
        const QByteArray busStr = (serCfg.protocol == SerialProtocol::Rs422)
            ? (p.busId == 1 ? QByteArray("RX") : QByteArray("TX"))
            : (serCfg.protocol == SerialProtocol::Rs485 ? QByteArray("485") : QByteArray("BUS"));
        writeBuf.append(QByteArray::number(i + 1ULL));
        writeBuf.append(',');
        writeBuf.append(QByteArray::number(p.startTimeMs, 'f', 6));
        writeBuf.append(',');
        writeBuf.append(QByteArray::number(p.endTimeMs, 'f', 6));
        writeBuf.append(',');
        writeBuf.append(busStr);
        writeBuf.append(',');
        writeBuf.append(QByteArray::number(p.frameCount));
        writeBuf.append(",\"");
        writeBuf.append(serRes.formatPacketHex(i, serCfg.dataBits, 0).toUtf8());
        writeBuf.append("\",\"");
        writeBuf.append(csvEscapeUtf8(serRes.formatPacketAscii(i, 0)));
        if (serCfg.decodeModbusRtu) {
            bool mbCrcErr = false;
            const QString mbTxt = serRes.formatPacketModbus(i, &mbCrcErr);
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(mbTxt));
            QString st = p.statusText;
            if (mbCrcErr && !st.contains(QStringLiteral("Modbus"))) {
                st = (p.errorCount > 0 && st != QStringLiteral("OK"))
                    ? (st + QStringLiteral(" · Modbus CRC错"))
                    : QStringLiteral("Modbus CRC错");
            }
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(st));
        } else {
            writeBuf.append("\",\"");
            writeBuf.append(csvEscapeUtf8(p.statusText));
        }
        writeBuf.append('"');
        appendUtc(writeBuf, p.startTimeMs);
        writeBuf.append('\n');
        ++writtenRows;
        if (writeBuf.size() >= 245760 && !flushBuf(file)) {
            if (errOut) *errOut = file.errorString();
            return false;
        }
        return true;
    };

    auto appendSerialFrameRow = [&](quint64 i, const SerialDecodedFrame &f) -> bool {
        writeBuf.append(QByteArray::number(i + 1ULL));
        writeBuf.append(',');
        writeBuf.append(QByteArray::number(f.startTimeMs, 'f', 6));
        writeBuf.append(',');
        writeBuf.append(QByteArray::number(f.endTimeMs, 'f', 6));
        writeBuf.append(',');
        writeBuf.append(f.busLabel(serCfg.protocol).toUtf8());
        writeBuf.append(",0x");
        writeBuf.append(f.formatValue(SerialDisplayRadix::Hex, serCfg.dataBits).toUtf8());
        writeBuf.append(',');
        writeBuf.append(QByteArray::number(f.value));
        writeBuf.append(",\"");
        writeBuf.append(csvEscapeUtf8(f.asciiChar()));
        writeBuf.append("\",\"");
        writeBuf.append(csvEscapeUtf8(f.statusText()));
        writeBuf.append('"');
        appendUtc(writeBuf, f.startTimeMs);
        writeBuf.append('\n');
        ++writtenRows;
        if (writeBuf.size() >= 245760 && !flushBuf(file)) {
            if (errOut) *errOut = file.errorString();
            return false;
        }
        return true;
    };

    if (packetView && nPkts > 0) {
        writeBuf.append((serCfg.decodeModbusRtu
            ? QStringLiteral("序号,起始时间(ms),结束时间(ms),总线,字节数,HEX报文,ASCII,Modbus_RTU,状态")
            : QStringLiteral("序号,起始时间(ms),结束时间(ms),总线,字节数,HEX报文,ASCII,状态")).toUtf8());
        writeBuf.append(utcHeader);
        writeBuf.append('\n');
        if (mode == CsvExportMode::FilteredIndices) {
            const quint64 nSel = quint64(filteredIndices.size());
            for (quint64 pos = 0; pos < nSel; ++pos) {
                if ((pos & 0x3FFULL) == 0) {
                    if (cancel && cancel->load(std::memory_order_relaxed)) {
                        file.cancelWriting();
                        if (errOut) *errOut = QStringLiteral("已取消导出");
                        return false;
                    }
                    if (onProgress) {
                        const int pct = int((pos * 100ULL) / qMax<quint64>(1ULL, nSel));
                        if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                    }
                }
                const quint64 idx = filteredIndices.at(int(pos));
                if (idx < nPkts && !appendSerialPktRow(idx)) return false;
            }
        } else if (mode == CsvExportMode::ErrorsOnly) {
            for (quint64 blk = 0; blk < nPkts; blk += 64ULL) {
                if ((blk & 0x3FFULL) == 0) {
                    if (cancel && cancel->load(std::memory_order_relaxed)) {
                        file.cancelWriting();
                        if (errOut) *errOut = QStringLiteral("已取消导出");
                        return false;
                    }
                    if (onProgress) {
                        const int pct = int((blk * 100ULL) / qMax<quint64>(1ULL, nPkts));
                        if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                    }
                }
                const quint64 blkEnd = std::min<quint64>(nPkts, blk + 64ULL);
                if (serRes.store && !serRes.store->anyPacketErrorInRange(blk, blkEnd))
                    continue;
                for (quint64 i = blk; i < blkEnd; ++i) {
                    const SerialDecodedPacket p = serRes.packetHeaderAt(i);
                    if (p.errorCount == 0) continue;
                    if (!appendSerialPktRow(i)) return false;
                }
            }
        } else {
            for (quint64 i = 0; i < nPkts; ++i) {
                if ((i & 0x3FFULL) == 0) {
                    if (cancel && cancel->load(std::memory_order_relaxed)) {
                        file.cancelWriting();
                        if (errOut) *errOut = QStringLiteral("已取消导出");
                        return false;
                    }
                    if (onProgress) {
                        const int pct = int((i * 100ULL) / qMax<quint64>(1ULL, nPkts));
                        if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                    }
                }
                if (!appendSerialPktRow(i)) return false;
            }
        }
    } else {
        writeBuf.append(QStringLiteral("序号,起始时间(ms),结束时间(ms),总线,HEX,DEC,ASCII,状态").toUtf8());
        writeBuf.append(utcHeader);
        writeBuf.append('\n');
        if (mode == CsvExportMode::FilteredIndices) {
            const quint64 nSel = quint64(filteredIndices.size());
            for (quint64 pos = 0; pos < nSel; ++pos) {
                if ((pos & 0x7FFULL) == 0) {
                    if (cancel && cancel->load(std::memory_order_relaxed)) {
                        file.cancelWriting();
                        if (errOut) *errOut = QStringLiteral("已取消导出");
                        return false;
                    }
                    if (onProgress) {
                        const int pct = int((pos * 100ULL) / qMax<quint64>(1ULL, nSel));
                        if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                    }
                }
                const quint64 idx = filteredIndices.at(int(pos));
                if (idx < nFrames) {
                    const SerialDecodedFrame f = serRes.frameAt(idx);
                    if (!appendSerialFrameRow(idx, f)) return false;
                }
            }
        } else if (mode == CsvExportMode::ErrorsOnly && serRes.store) {
            std::vector<CompactSerialFrame> chunk(4096);
            quint64 off = 0;
            while (off < nFrames) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    file.cancelWriting();
                    if (errOut) *errOut = QStringLiteral("已取消导出");
                    return false;
                }
                if (onProgress) {
                    const int pct = int((off * 100ULL) / qMax<quint64>(1ULL, nFrames));
                    if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                }
                const quint64 got = serRes.store->readFrames(off, std::min<quint64>(4096ULL, nFrames - off), chunk.data());
                if (got == 0) break;
                for (quint64 k = 0; k < got; ++k) {
                    if (!chunk[size_t(k)].hasError()) continue;
                    const SerialDecodedFrame f = serRes.frameAt(off + k);
                    if (!appendSerialFrameRow(off + k, f)) return false;
                }
                off += got;
            }
        } else {
            for (quint64 i = 0; i < nFrames; ++i) {
                if ((i & 0x7FFULL) == 0) {
                    if (cancel && cancel->load(std::memory_order_relaxed)) {
                        file.cancelWriting();
                        if (errOut) *errOut = QStringLiteral("已取消导出");
                        return false;
                    }
                    if (onProgress) {
                        const int pct = int((i * 100ULL) / qMax<quint64>(1ULL, nFrames));
                        if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                    }
                }
                const SerialDecodedFrame f = serRes.frameAt(i);
                if (mode == CsvExportMode::ErrorsOnly && !f.hasError()) continue;
                if (!appendSerialFrameRow(i, f)) return false;
            }
        }
    }
    if (writtenRows == 0 && mode != CsvExportMode::All) {
        file.cancelWriting();
        if (errOut) *errOut = QStringLiteral("当前条件下无匹配的串口记录可导出");
        return false;
    }
    if (!flushBuf(file) || !file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    if (onProgress) onProgress(100);
    return true;
}

bool exportReportSnapshotToFile(
    ProtocolBusKind activeBus,
    qint64 baseEpochNs,
    const SerialDecoderConfig &serCfg,
    const SerialDecodeResult &serRes,
    const SpiDecoderConfig &spiCfg,
    const SpiDecodeResult &spiRes,
    const QString &path,
    QString *errOut)
{
    if (path.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("输出路径为空");
        return false;
    }
    const bool isSpi = (activeBus == ProtocolBusKind::Spi);
    if (isSpi ? !spiRes.hasAnyWords() : !serRes.hasAnyFrames()) {
        if (errOut) *errOut = QStringLiteral("当前无解码数据可生成诊断报告");
        return false;
    }

    QStringList lines;
    lines << QStringLiteral("======================================================================");
    lines << QStringLiteral("  加固型分布式存储示波器 — 协议解码诊断报告");
    lines << QStringLiteral("======================================================================");
    lines << QStringLiteral("生成时间: %1").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    if (baseEpochNs >= 0) {
        lines << QStringLiteral("时间基准: %1 (%2)")
            .arg(formatDisplayEpochNsClock(baseEpochNs, 9, true),
                 displayTimeZoneShortLabel(baseEpochNs));
    }

    constexpr int kMaxSampleErrors = 200;
    QStringList errSampleLines;

    if (isSpi) {
        const quint64 nTxs = spiRes.transactionCount();
        const quint64 nWords = spiRes.wordCount();
        const quint64 nErrWords = spiRes.totalErrorWordCount();
        const double errRate = (nWords > 0) ? (double(nErrWords) * 100.0 / double(nWords)) : 0.0;

        lines << QStringLiteral("协议类型: SPI (Mode %1, CPOL=%2, CPHA=%3)")
            .arg(spiCfg.spiMode()).arg(spiCfg.cpol).arg(spiCfg.cpha);
        lines << QStringLiteral("位宽/位序: %1 bit / %2")
            .arg(spiCfg.wordBits)
            .arg(spiCfg.bitOrder == SerialBitOrder::MsbFirst ? QStringLiteral("MSB First") : QStringLiteral("LSB First"));
        lines << QStringLiteral("通道绑定: SCLK=CH%1, MOSI=%2, MISO=%3, CS=%4")
            .arg(spiCfg.sclkCh + 1)
            .arg(spiCfg.hasMosi() ? QStringLiteral("CH%1").arg(spiCfg.mosiCh + 1) : QStringLiteral("未启用"))
            .arg(spiCfg.hasMiso() ? QStringLiteral("CH%1").arg(spiCfg.misoCh + 1) : QStringLiteral("未启用"))
            .arg(spiCfg.hasCs() ? QStringLiteral("CH%1").arg(spiCfg.csCh + 1) : QStringLiteral("无 CS (按空闲超时分包)"));
        if (spiRes.samplesPerSclk > 0.0)
            lines << QStringLiteral("过采样率: %1 点/SCLK").arg(spiRes.samplesPerSclk, 0, 'f', 2);
        if (!spiRes.summaryNote.isEmpty())
            lines << QStringLiteral("解析摘要: %1").arg(spiRes.summaryNote);

        quint64 incompleteCnt = 0;
        quint64 glitchCnt = 0;
        if (nErrWords > 0) {
            auto collectWord = [&](quint64 wIdx, const SpiDecodedWord &w) {
                if (w.incompleteWord) ++incompleteCnt;
                if (w.clkGlitchWarning) ++glitchCnt;
                if (errSampleLines.size() < kMaxSampleErrors) {
                    const QString mosi = w.hasMosi ? w.formatMosi(SerialDisplayRadix::Hex, spiCfg.wordBits) : QStringLiteral("-");
                    const QString miso = w.hasMiso ? w.formatMiso(SerialDisplayRadix::Hex, spiCfg.wordBits) : QStringLiteral("-");
                    errSampleLines << QStringLiteral("  #%1 | Tx#%2 | %3 | %4 bit | MOSI=%5 MISO=%6 | %7")
                        .arg(wIdx + 1ULL)
                        .arg(w.transactionId + 1)
                        .arg(formatTimestampMs(w.startTimeMs, baseEpochNs))
                        .arg(w.bitCount)
                        .arg(mosi, miso, w.statusText());
                }
            };
            if (spiRes.store && nTxs > 0) {
                std::vector<CompactSpiWord> buf(256);
                for (quint64 blk = 0; blk < nTxs; blk += 64ULL) {
                    const quint64 blkEnd = std::min<quint64>(nTxs, blk + 64ULL);
                    if (!spiRes.store->anyTxErrorInRange(blk, blkEnd)) continue;
                    for (quint64 t = blk; t < blkEnd; ++t) {
                        CompactSpiTransaction tx{};
                        if (!spiRes.store->readTransaction(t, tx) || !tx.hasError()) continue;
                        quint64 cur = tx.firstWordIdx;
                        const quint64 endW = std::min<quint64>(nWords, tx.firstWordIdx + tx.wordCount);
                        while (cur < endW) {
                            const quint64 want = std::min<quint64>(buf.size(), endW - cur);
                            const quint64 got = spiRes.store->readWords(cur, want, buf.data());
                            if (got == 0) break;
                            for (quint64 k = 0; k < got; ++k) {
                                if (!buf[size_t(k)].hasError()) continue;
                                collectWord(cur + k, spiRes.wordAt(cur + k));
                            }
                            cur += got;
                        }
                    }
                }
            } else {
                for (quint64 i = 0; i < nWords; ++i) {
                    const SpiDecodedWord w = spiRes.wordAt(i);
                    if (w.hasError()) collectWord(i, w);
                }
            }
        }

        lines << QString();
        lines << QStringLiteral("----------------------------------------------------------------------");
        lines << QStringLiteral("统计汇总");
        lines << QStringLiteral("----------------------------------------------------------------------");
        lines << QStringLiteral("总事务数: %1").arg(nTxs);
        lines << QStringLiteral("总数据字: %1").arg(nWords);
        lines << QStringLiteral("异常字数: %1 (%2%)").arg(nErrWords).arg(errRate, 0, 'f', 4);
        lines << QStringLiteral("  - 残缺字 (Incomplete): %1").arg(incompleteCnt);
        lines << QStringLiteral("  - 时钟毛刺 (ClkGlitch): %1").arg(glitchCnt);
    } else {
        const quint64 nPkts = serRes.packetCount();
        const quint64 nFrames = serRes.frameCount();
        const quint64 nErrFrames = serRes.totalErrorFrameCount();
        const double errRate = (nFrames > 0) ? (double(nErrFrames) * 100.0 / double(nFrames)) : 0.0;

        const QString protoName = (serCfg.protocol == SerialProtocol::Rs422)
            ? QStringLiteral("RS-422 (全双工差分)")
            : (serCfg.protocol == SerialProtocol::Rs485
                ? QStringLiteral("RS-485 (半双工差分)")
                : (serCfg.protocol == SerialProtocol::Rs232
                    ? QStringLiteral("RS-232")
                    : QStringLiteral("UART TTL")));
        QString parityName = QStringLiteral("N");
        switch (serCfg.parity) {
        case SerialParity::Even:  parityName = QStringLiteral("E"); break;
        case SerialParity::Odd:   parityName = QStringLiteral("O"); break;
        case SerialParity::Mark:  parityName = QStringLiteral("M"); break;
        case SerialParity::Space: parityName = QStringLiteral("S"); break;
        default: break;
        }
        lines << QStringLiteral("协议类型: %1").arg(protoName);
        lines << QStringLiteral("帧格式  : %1 bps, %2-%3-%4")
            .arg(serCfg.baudRate).arg(serCfg.dataBits).arg(parityName).arg(serCfg.stopBits, 0, 'g', 3);
        if (!serCfg.differential) {
            lines << QStringLiteral("通道绑定: CH%1").arg(serCfg.chA + 1);
        } else if (serCfg.protocol == SerialProtocol::Rs422) {
            lines << QStringLiteral("通道绑定: TX+(CH%1)/TX-(CH%2)%3")
                .arg(serCfg.chA + 1).arg(serCfg.chB + 1)
                .arg(serCfg.hasRxBus()
                     ? QStringLiteral(", RX+(CH%1)/RX-(CH%2)").arg(serCfg.rxChA + 1).arg(serCfg.rxChB + 1)
                     : QString());
        } else {
            lines << QStringLiteral("通道绑定: A+=CH%1, B-=CH%2").arg(serCfg.chA + 1).arg(serCfg.chB + 1);
        }
        if (serRes.samplesPerBit > 0.0)
            lines << QStringLiteral("过采样率: %1 点/bit").arg(serRes.samplesPerBit, 0, 'f', 2);
        if (!serRes.summaryNote.isEmpty())
            lines << QStringLiteral("解析摘要: %1").arg(serRes.summaryNote);

        quint64 parityCnt = 0;
        quint64 framingCnt = 0;
        quint64 breakCnt = 0;
        quint64 txErrCnt = 0;
        quint64 rxErrCnt = 0;
        if (nErrFrames > 0) {
            auto collectFrame = [&](quint64 fIdx, const SerialDecodedFrame &f) {
                if (f.parityError) ++parityCnt;
                if (f.framingError) ++framingCnt;
                if (f.isBreak) ++breakCnt;
                if (f.busId == 1) ++rxErrCnt; else ++txErrCnt;
                if (errSampleLines.size() < kMaxSampleErrors) {
                    errSampleLines << QStringLiteral("  #%1 | %2 | %3 | 0x%4 (%5) | %6")
                        .arg(fIdx + 1ULL)
                        .arg(f.busLabel(serCfg.protocol))
                        .arg(formatTimestampMs(f.startTimeMs, baseEpochNs))
                        .arg(f.formatValue(SerialDisplayRadix::Hex, serCfg.dataBits))
                        .arg(f.asciiChar())
                        .arg(f.statusText());
                }
            };
            if (serRes.store && nPkts > 0) {
                std::vector<CompactSerialFrame> buf(256);
                for (quint64 blk = 0; blk < nPkts; blk += 64ULL) {
                    const quint64 blkEnd = std::min<quint64>(nPkts, blk + 64ULL);
                    if (!serRes.store->anyPacketErrorInRange(blk, blkEnd)) continue;
                    for (quint64 pIdx = blk; pIdx < blkEnd; ++pIdx) {
                        CompactSerialPacket p{};
                        if (!serRes.store->readPacket(pIdx, p) || !p.hasError()) continue;
                        quint64 cur = p.firstFrameIdx;
                        quint32 matchedInPkt = 0;
                        while (cur < nFrames && matchedInPkt < p.frameCount) {
                            const quint64 want = std::min<quint64>(buf.size(), nFrames - cur);
                            const quint64 got = serRes.store->readFrames(cur, want, buf.data());
                            if (got == 0) break;
                            bool pastEnd = false;
                            for (quint64 k = 0; k < got && matchedInPkt < p.frameCount; ++k) {
                                const auto &cf = buf[size_t(k)];
                                if (cf.startSample > p.endSample) { pastEnd = true; break; }
                                if (cf.busId != p.busId) continue;
                                ++matchedInPkt;
                                if (cf.hasError())
                                    collectFrame(cur + k, serRes.frameAt(cur + k));
                            }
                            if (pastEnd) break;
                            cur += got;
                        }
                    }
                }
            } else {
                for (quint64 i = 0; i < nFrames; ++i) {
                    const SerialDecodedFrame f = serRes.frameAt(i);
                    if (f.hasError()) collectFrame(i, f);
                }
            }
        }

        lines << QString();
        lines << QStringLiteral("----------------------------------------------------------------------");
        lines << QStringLiteral("统计汇总");
        lines << QStringLiteral("----------------------------------------------------------------------");
        lines << QStringLiteral("总报文数: %1").arg(nPkts);
        lines << QStringLiteral("总字节数: %1").arg(nFrames);
        lines << QStringLiteral("异常帧数: %1 (%2%)").arg(nErrFrames).arg(errRate, 0, 'f', 4);
        lines << QStringLiteral("  - 校验错误 (Parity) : %1").arg(parityCnt);
        lines << QStringLiteral("  - 帧格式错 (Framing): %1").arg(framingCnt);
        lines << QStringLiteral("  - 总线中断 (BREAK)  : %1").arg(breakCnt);
        if (serCfg.hasRxBus())
            lines << QStringLiteral("  - 分总线分布        : TX=%1, RX=%2").arg(txErrCnt).arg(rxErrCnt);
    }

    lines << QString();
    lines << QStringLiteral("----------------------------------------------------------------------");
    if (errSampleLines.isEmpty()) {
        lines << QStringLiteral("异常明细: 无异常（全部帧校验通过）");
    } else {
        lines << QStringLiteral("异常明细（前 %1 条）").arg(errSampleLines.size());
        lines << QStringLiteral("----------------------------------------------------------------------");
        lines << errSampleLines;
    }
    lines << QStringLiteral("======================================================================");

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    QByteArray out("\xEF\xBB\xBF");
    out.append(lines.join(QStringLiteral("\r\n")).toUtf8());
    out.append("\r\n");
    if (file.write(out) != out.size() || !file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// ProtocolTableModel（虚拟化分页模型：零拷贝恒等映射 + 流式增量插入 + 亿级防溢出）
// ============================================================================

ProtocolTableModel::ProtocolTableModel(QObject *parent)
    : QAbstractTableModel(parent)
{
}

quint64 ProtocolTableModel::totalSourceCount() const
{
    if (isGenericBusKind(m_busKind))
        return m_busResult.frameCount();
    if (m_busKind == ProtocolBusKind::Spi)
        return m_packetView ? m_spiResult.transactionCount() : m_spiResult.wordCount();
    return m_packetView ? m_result.packetCount() : m_result.frameCount();
}

bool ProtocolTableModel::isDisplayCapped() const
{
    return m_useIdentityMap && (totalSourceCount() > quint64(kMaxDisplayRows));
}

void ProtocolTableModel::setDataIdentity(const SerialDecoderConfig &cfg,
                                         const SerialDecodeResult &result,
                                         bool packetView,
                                         int busFilter,
                                         bool errorsOnly)
{
    beginResetModel();
    m_busKind = ProtocolBusKind::Serial;
    m_cfg = cfg;
    m_result = result;
    m_packetView = packetView;
    m_busFilter = busFilter;
    m_errorsOnly = errorsOnly;
    m_visibleIndices.clear();
    m_filterTruncated = false;
    m_useIdentityMap = true;
    m_identityRowCount = int(qMin<quint64>(totalSourceCount(), quint64(kMaxDisplayRows)));
    endResetModel();
}

void ProtocolTableModel::setSpiDataIdentity(const SpiDecoderConfig &cfg,
                                            const SpiDecodeResult &result,
                                            bool packetView,
                                            bool errorsOnly)
{
    beginResetModel();
    m_busKind = ProtocolBusKind::Spi;
    m_spiCfg = cfg;
    m_spiResult = result;
    m_packetView = packetView;
    m_errorsOnly = errorsOnly;
    m_visibleIndices.clear();
    m_filterTruncated = false;
    m_useIdentityMap = true;
    m_identityRowCount = int(qMin<quint64>(totalSourceCount(), quint64(kMaxDisplayRows)));
    endResetModel();
}

void ProtocolTableModel::setBusDataIdentity(ProtocolBusKind bus,
                                            const BusDecodeResult &result,
                                            bool errorsOnly)
{
    beginResetModel();
    m_busKind = bus;
    m_busResult = result;
    m_errorsOnly = errorsOnly;
    m_visibleIndices.clear();
    m_filterTruncated = false;
    m_useIdentityMap = true;
    m_identityRowCount = int(qMin<quint64>(totalSourceCount(), quint64(kMaxDisplayRows)));
    endResetModel();
}

void ProtocolTableModel::applyFilteredIndices(QVector<quint64> &&indices, bool truncated)
{
    beginResetModel();
    m_useIdentityMap = false;
    m_identityRowCount = 0;
    m_visibleIndices = std::move(indices);
    m_filterTruncated = truncated;
    endResetModel();
}

void ProtocolTableModel::refreshStreamingCounts()
{
    if (!m_useIdentityMap) return;
    const int target = int(qMin<quint64>(totalSourceCount(), quint64(kMaxDisplayRows)));
    if (target > m_identityRowCount) {
        beginInsertRows(QModelIndex(), m_identityRowCount, target - 1);
        m_identityRowCount = target;
        endInsertRows();
    } else if (target < m_identityRowCount) {
        beginResetModel();
        m_identityRowCount = target;
        endResetModel();
    }
}

void ProtocolTableModel::setDataAndFilter(const SerialDecoderConfig &cfg,
                                          const SerialDecodeResult &result,
                                          bool packetView,
                                          int busFilter,
                                          bool errorsOnly,
                                          const QString &filterText)
{
    const QString filter = filterText.trimmed();
    const bool unfiltered = filter.isEmpty() && !errorsOnly && (busFilter == 0);
    if (unfiltered) {
        setDataIdentity(cfg, result, packetView, busFilter, errorsOnly);
        return;
    }

    beginResetModel();
    m_busKind = ProtocolBusKind::Serial;
    m_cfg = cfg;
    m_result = result;
    m_packetView = packetView;
    m_busFilter = busFilter;
    m_errorsOnly = errorsOnly;
    m_useIdentityMap = false;
    m_identityRowCount = 0;
    m_visibleIndices.clear();
    m_filterTruncated = false;
    runFilterSyncOrAsyncSerial(m_cfg, m_result, m_packetView, m_busFilter, m_errorsOnly,
                               filter, m_visibleIndices, m_filterTruncated);
    endResetModel();
}

void ProtocolTableModel::setSpiDataAndFilter(const SpiDecoderConfig &cfg,
                                             const SpiDecodeResult &result,
                                             bool packetView,
                                             bool errorsOnly,
                                             const QString &filterText)
{
    const QString filter = filterText.trimmed();
    const bool unfiltered = filter.isEmpty() && !errorsOnly;
    if (unfiltered) {
        setSpiDataIdentity(cfg, result, packetView, errorsOnly);
        return;
    }

    beginResetModel();
    m_busKind = ProtocolBusKind::Spi;
    m_spiCfg = cfg;
    m_spiResult = result;
    m_packetView = packetView;
    m_errorsOnly = errorsOnly;
    m_useIdentityMap = false;
    m_identityRowCount = 0;
    m_visibleIndices.clear();
    m_filterTruncated = false;
    runFilterSyncOrAsyncSpi(m_spiCfg, m_spiResult, m_packetView, m_errorsOnly,
                            filter, m_visibleIndices, m_filterTruncated);
    endResetModel();
}

void ProtocolTableModel::setBusDataAndFilter(ProtocolBusKind bus,
                                             const BusDecodeResult &result,
                                             bool errorsOnly,
                                             const QString &filterText)
{
    const QString filter = filterText.trimmed();
    if (filter.isEmpty() && !errorsOnly) {
        setBusDataIdentity(bus, result, errorsOnly);
        return;
    }

    beginResetModel();
    m_busKind = bus;
    m_busResult = result;
    m_errorsOnly = errorsOnly;
    m_useIdentityMap = false;
    m_identityRowCount = 0;
    m_filterTruncated = false;
    m_visibleIndices.clear();
    runFilterSyncOrAsyncBus(m_busResult, m_errorsOnly, filter, m_visibleIndices, m_filterTruncated);
    endResetModel();
}

void ProtocolTableModel::setBaseEpochNs(qint64 epochNs)
{
    if (m_baseEpochNs == epochNs) return;
    m_baseEpochNs = epochNs;
    emit headerDataChanged(Qt::Horizontal, 1, 1);
    if (rowCount() > 0)
        emit dataChanged(index(0, 1), index(rowCount() - 1, 1), {Qt::DisplayRole});
}

void ProtocolTableModel::refreshDisplayTimeZone()
{
    if (m_baseEpochNs < 0) return;
    emit headerDataChanged(Qt::Horizontal, 1, 1);
    if (rowCount() > 0)
        emit dataChanged(index(0, 1), index(rowCount() - 1, 1), {Qt::DisplayRole});
}

int ProtocolTableModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return m_useIdentityMap ? m_identityRowCount : m_visibleIndices.size();
}

int ProtocolTableModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : 7;
}

QVariant ProtocolTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole || section < 0 || section >= 7)
        return QVariant();
    if (section == 1 && m_baseEpochNs >= 0)
        return QStringLiteral("起始时刻 (%1)").arg(displayTimeZoneShortLabel(m_baseEpochNs));
    if (isGenericBusKind(m_busKind)) {
        static const char *const kBusHeaders[] = {
            "#", "起始时间", "类型", "地址 / ID", "数据", "详情", "状态"
        };
        return QString::fromUtf8(kBusHeaders[section]);
    }
    if (m_busKind == ProtocolBusKind::Spi) {
        if (m_packetView) {
            static const char *const kSpiTxHeaders[] = {
                "#", "起始时间", "字数", "MOSI", "MISO", "ASCII", "状态"
            };
            return QString::fromUtf8(kSpiTxHeaders[section]);
        }
        static const char *const kSpiWordHeaders[] = {
            "#", "起始时间", "事务#", "MOSI", "MISO", "ASCII", "状态"
        };
        return QString::fromUtf8(kSpiWordHeaders[section]);
    }
    if (m_packetView) {
        if (m_cfg.decodeModbusRtu && section == 5)
            return QStringLiteral("Modbus RTU 语义");
        static const char *kPacketHeaders[] = {
            "#", "起始时间", "总线", "字节数", "HEX 报文", "ASCII", "状态"
        };
        return QString::fromUtf8(kPacketHeaders[section]);
    }
    static const char *kByteHeaders[] = {
        "#", "起始时间", "总线", "HEX", "DEC", "ASCII", "状态"
    };
    return QString::fromUtf8(kByteHeaders[section]);
}

quint64 ProtocolTableModel::sourceIndex64AtRow(int row) const
{
    if (row < 0) return std::numeric_limits<quint64>::max();
    if (m_useIdentityMap)
        return (row < m_identityRowCount) ? quint64(row) : std::numeric_limits<quint64>::max();
    if (row >= m_visibleIndices.size()) return std::numeric_limits<quint64>::max();
    return m_visibleIndices.at(row);
}

int ProtocolTableModel::sourceIndexAtRow(int row) const
{
    const quint64 idx = sourceIndex64AtRow(row);
    if (idx >= quint64(std::numeric_limits<int>::max())) return -1;
    return int(idx);
}

QString ProtocolTableModel::formatSpiTxDataAt(quint64 txIdx, bool isMosi) const
{
    if ((isMosi && !m_spiCfg.hasMosi()) || (!isMosi && !m_spiCfg.hasMiso()))
        return QStringLiteral("-");
    return m_spiResult.formatTxData(txIdx, isMosi, m_spiCfg.radix, m_spiCfg.wordBits, 64);
}

QString ProtocolTableModel::formatSpiTxAsciiAt(quint64 txIdx) const
{
    return m_spiResult.formatTxAscii(txIdx, m_spiCfg.hasMosi(), m_spiCfg.hasMiso(), m_spiCfg.wordBits, 64);
}

QString ProtocolTableModel::spiCellText(int row, int col) const
{
    const quint64 idx = sourceIndex64AtRow(row);
    if (idx == std::numeric_limits<quint64>::max()) return QString();
    if (m_packetView) {
        const SpiDecodedTransaction tx = m_spiResult.transactionHeaderAt(idx);
        switch (col) {
        case 0: return QString::number(idx + 1ULL);
        case 1: return formatTimestampMs(tx.startTimeMs, m_baseEpochNs);
        case 2: return QString::number(tx.wordCount);
        case 3: return formatSpiTxDataAt(idx, true);
        case 4: return formatSpiTxDataAt(idx, false);
        case 5: return formatSpiTxAsciiAt(idx);
        case 6: return tx.statusText;
        default: return QString();
        }
    }
    const SpiDecodedWord w = m_spiResult.wordAt(idx);
    auto fmtWordSide = [this](bool enabled, const QString &valText) -> QString {
        if (!enabled) return QStringLiteral("-");
        if (m_spiCfg.radix == SerialDisplayRadix::Hex &&
            !valText.isEmpty() && valText != QStringLiteral("-") &&
            !valText.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
            return QStringLiteral("0x%1").arg(valText);
        }
        return valText;
    };
    switch (col) {
    case 0: return QString::number(idx + 1ULL);
    case 1: return formatTimestampMs(w.startTimeMs, m_baseEpochNs);
    case 2: return QString::number(w.transactionId + 1);
    case 3: return fmtWordSide(w.hasMosi, w.hasMosi ? w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits) : QString());
    case 4: return fmtWordSide(w.hasMiso, w.hasMiso ? w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits) : QString());
    case 5: return w.asciiPairText(m_spiCfg.wordBits);
    case 6: return w.statusText();
    default: return QString();
    }
}

QString ProtocolTableModel::busCellText(int row, int col) const
{
    const quint64 idx = sourceIndex64AtRow(row);
    if (idx >= m_busResult.frameCount()) return QString();
    const BusDecodedFrame f = m_busResult.frameAt(idx);
    switch (col) {
    case 0: return QString::number(idx + 1ULL);
    case 1: return formatTimestampMs(f.startTimeMs, m_baseEpochNs);
    case 2: return f.typeTag;
    case 3: return f.idText;
    case 4: return f.dataText;
    case 5: return f.detailText;
    case 6: return f.statusText;
    default: return QString();
    }
}

QString ProtocolTableModel::cellText(int row, int col) const
{
    if (isGenericBusKind(m_busKind))
        return busCellText(row, col);
    if (m_busKind == ProtocolBusKind::Spi)
        return spiCellText(row, col);
    const quint64 idx = sourceIndex64AtRow(row);
    if (idx == std::numeric_limits<quint64>::max()) return QString();
    if (m_packetView) {
        const SerialDecodedPacket p = m_result.packetHeaderAt(idx);
        switch (col) {
        case 0: return QString::number(idx + 1ULL);
        case 1: return formatTimestampMs(p.startTimeMs, m_baseEpochNs);
        case 2:
            if (m_cfg.protocol == SerialProtocol::Rs422)
                return (p.busId == 1) ? QStringLiteral("RX") : QStringLiteral("TX");
            return (m_cfg.protocol == SerialProtocol::Rs485) ? QStringLiteral("485") : QStringLiteral("BUS");
        case 3: return QString::number(p.frameCount);
        case 4: return m_result.formatPacketHex(idx, m_cfg.dataBits, 64);
        case 5:
            if (m_cfg.decodeModbusRtu)
                return m_result.formatPacketModbus(idx);
            return m_result.formatPacketAscii(idx, 64);
        case 6: {
            if (!m_cfg.decodeModbusRtu || p.statusText.contains(QStringLiteral("Modbus")))
                return p.statusText;
            bool mbCrcErr = false;
            m_result.formatPacketModbus(idx, &mbCrcErr);
            if (!mbCrcErr)
                return p.statusText;
            return (p.errorCount > 0 && p.statusText != QStringLiteral("OK"))
                ? (p.statusText + QStringLiteral(" · Modbus CRC错"))
                : QStringLiteral("Modbus CRC错");
        }
        default: return QString();
        }
    }
    const SerialDecodedFrame f = m_result.frameAt(idx);
    switch (col) {
    case 0: return QString::number(idx + 1ULL);
    case 1: return formatTimestampMs(f.startTimeMs, m_baseEpochNs);
    case 2: return f.busLabel(m_cfg.protocol);
    case 3: return QStringLiteral("0x%1").arg(f.formatValue(SerialDisplayRadix::Hex, m_cfg.dataBits));
    case 4: return QString::number(f.value);
    case 5: return f.asciiChar();
    case 6: return f.statusText();
    default: return QString();
    }
}

QVariant ProtocolTableModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid()) return QVariant();
    const int row = index.row();
    const int col = index.column();
    const int totalRows = rowCount();
    if (row < 0 || row >= totalRows || col < 0 || col >= 7)
        return QVariant();

    const quint64 idx = sourceIndex64AtRow(row);
    if (idx == std::numeric_limits<quint64>::max()) return QVariant();

    if (role == Qt::DisplayRole)
        return cellText(row, col);

    if (role == Qt::FontRole) {
        static const QFont kMonoFont([]() {
            QFont f(QStringLiteral("Consolas"));
            f.setPointSize(9);
            return f;
        }());
        return kMonoFont;
    }

    if (isGenericBusKind(m_busKind)) {
        if (idx >= m_busResult.frameCount()) return QVariant();
        const BusDecodedFrame f = m_busResult.frameAt(idx);
        if (role == Qt::ToolTipRole && col >= 2)
            return QStringLiteral("%1 | %2 | %3\n%4").arg(f.typeTag, f.idText, f.dataText, f.detailText);
        if (role == Qt::TextAlignmentRole) {
            if (col == 0 || col == 2) return int(Qt::AlignCenter);
            return int(Qt::AlignVCenter | Qt::AlignLeft);
        }
        if (role == Qt::BackgroundRole && f.hasError)
            return QBrush(QColor(0x3D, 0x15, 0x1B));
        if (role == Qt::ForegroundRole) {
            if (col == 2) return QBrush(QColor(QStringLiteral("#F0C36D")));
            if (col == 3) return QBrush(QColor(QStringLiteral("#79D0EE")));
            if (col == 4) return QBrush(QColor(QStringLiteral("#6EDBA8")));
            if (col == 6) return QBrush(f.hasError ? QColor(QStringLiteral("#FF8A8A"))
                                                   : QColor(QStringLiteral("#65C69F")));
        }
        return QVariant();
    }

    if (m_busKind == ProtocolBusKind::Spi) {
        if (role == Qt::ToolTipRole && (col >= 3 && col <= 6))
            return spiCellText(row, col);

        if (m_packetView) {
            const SpiDecodedTransaction tx = m_spiResult.transactionHeaderAt(idx);
            if (role == Qt::TextAlignmentRole) {
                if (col == 0 || col == 2) return int(Qt::AlignCenter);
                return int(Qt::AlignVCenter | Qt::AlignLeft);
            }
            if (role == Qt::BackgroundRole && tx.hasError())
                return QBrush(QColor(0x3D, 0x15, 0x1B));
            if (role == Qt::ForegroundRole) {
                if (col == 3) return QBrush(QColor(QStringLiteral("#79D0EE")));
                if (col == 4) return QBrush(QColor(QStringLiteral("#6EDBA8")));
                if (col == 6)
                    return QBrush(tx.hasError() ? QColor(QStringLiteral("#FF8A8A"))
                                                : QColor(QStringLiteral("#8598AE")));
            }
            return QVariant();
        }

        const SpiDecodedWord w = m_spiResult.wordAt(idx);
        if (role == Qt::TextAlignmentRole)
            return (col != 1) ? int(Qt::AlignCenter) : int(Qt::AlignVCenter | Qt::AlignLeft);
        if (role == Qt::BackgroundRole && w.hasError())
            return QBrush(QColor(0x3D, 0x15, 0x1B));
        if (role == Qt::ForegroundRole) {
            if (col == 3) return QBrush(QColor(QStringLiteral("#79D0EE")));
            if (col == 4) return QBrush(QColor(QStringLiteral("#6EDBA8")));
            if (col == 6)
                return QBrush(w.hasError() ? QColor(QStringLiteral("#FF8A8A"))
                                           : QColor(QStringLiteral("#65C69F")));
        }
        return QVariant();
    }

    if (role == Qt::ToolTipRole && (col == 4 || col == 5 || col == 6))
        return cellText(row, col);

    if (m_packetView) {
        const SerialDecodedPacket p = m_result.packetHeaderAt(idx);
        if (role == Qt::TextAlignmentRole) {
            if (col == 0 || col == 2 || col == 3) return int(Qt::AlignCenter);
            return int(Qt::AlignVCenter | Qt::AlignLeft);
        }
        bool mbCrcErr = false;
        if (m_cfg.decodeModbusRtu && (role == Qt::BackgroundRole || role == Qt::ForegroundRole))
            m_result.formatPacketModbus(idx, &mbCrcErr);
        const bool pktErr = (p.errorCount > 0) || mbCrcErr;
        if (role == Qt::BackgroundRole && pktErr)
            return QBrush(QColor(0x3D, 0x15, 0x1B));
        if (role == Qt::ForegroundRole) {
            if (col == 2)
                return QBrush(p.busId == 1 ? QColor(QStringLiteral("#6EDBA8"))
                                           : QColor(QStringLiteral("#79D0EE")));
            if (col == 5 && m_cfg.decodeModbusRtu)
                return QBrush(mbCrcErr ? QColor(QStringLiteral("#FF8A8A"))
                                       : QColor(QStringLiteral("#6EDBA8")));
            if (col == 6)
                return QBrush(pktErr ? QColor(QStringLiteral("#FF8A8A"))
                                     : QColor(QStringLiteral("#8598AE")));
        }
        return QVariant();
    }

    const SerialDecodedFrame f = m_result.frameAt(idx);
    if (role == Qt::TextAlignmentRole)
        return (col != 1) ? int(Qt::AlignCenter) : int(Qt::AlignVCenter | Qt::AlignLeft);
    if (role == Qt::BackgroundRole && f.hasError())
        return QBrush(QColor(0x3D, 0x15, 0x1B));
    if (role == Qt::ForegroundRole) {
        if (col == 2)
            return QBrush(f.busId == 1 ? QColor(QStringLiteral("#6EDBA8"))
                                       : QColor(QStringLiteral("#79D0EE")));
        if (col == 6)
            return QBrush(f.hasError() ? QColor(QStringLiteral("#FF8A8A"))
                                       : QColor(QStringLiteral("#65C69F")));
    }
    return QVariant();
}

int ProtocolTableModel::findRowForFrame(int frameIndex) const
{
    const quint64 nFrames = m_result.frameCount();
    const int nRows = rowCount();
    if (m_busKind != ProtocolBusKind::Serial || frameIndex < 0 ||
        quint64(frameIndex) >= nFrames || nRows <= 0)
        return -1;

    const quint64 fIdx = quint64(frameIndex);
    if (!m_packetView) {
        if (m_useIdentityMap)
            return (fIdx < quint64(nRows)) ? int(fIdx) : -1;
        auto it = std::lower_bound(m_visibleIndices.cbegin(), m_visibleIndices.cend(), fIdx);
        if (it != m_visibleIndices.cend() && *it == fIdx)
            return int(it - m_visibleIndices.cbegin());
        return -1;
    }

    const SerialDecodedFrame fr = m_result.frameAt(fIdx);
    // 二分定位第一个 startTimeMs > fr.startTimeMs 的包行
    int lo = 0, hi = nRows;
    while (lo < hi) {
        const int mid = lo + ((hi - lo) >> 1);
        const quint64 pIdx = sourceIndex64AtRow(mid);
        const SerialDecodedPacket p = m_result.packetHeaderAt(pIdx);
        if (p.startTimeMs <= fr.startTimeMs) lo = mid + 1;
        else hi = mid;
    }
    const int hiRow = qMin(nRows - 1, lo);
    for (int r = hiRow; r >= 0; --r) {
        const SerialDecodedPacket p = m_result.packetHeaderAt(sourceIndex64AtRow(r));
        if (p.busId == fr.busId &&
            frameIndex >= p.firstFrameIdx &&
            fr.startTimeMs >= p.startTimeMs - 1e-6 &&
            fr.endTimeMs <= p.endTimeMs + 1e-6) {
            return r;
        }
        if (p.endTimeMs + 1e-6 < fr.startTimeMs && r < hiRow - 4)
            break;
    }
    for (int r = hiRow; r >= 0 && r >= hiRow - 16; --r) {
        const SerialDecodedPacket p = m_result.packetHeaderAt(sourceIndex64AtRow(r));
        if (frameIndex >= p.firstFrameIdx && frameIndex < p.firstFrameIdx + p.frameCount)
            return r;
    }
    return -1;
}

int ProtocolTableModel::findRowForSpiWord(int wordIndex) const
{
    const quint64 nWords = m_spiResult.wordCount();
    const int nRows = rowCount();
    if (m_busKind != ProtocolBusKind::Spi || wordIndex < 0 ||
        quint64(wordIndex) >= nWords || nRows <= 0)
        return -1;

    const quint64 wIdx = quint64(wordIndex);
    if (!m_packetView) {
        if (m_useIdentityMap)
            return (wIdx < quint64(nRows)) ? int(wIdx) : -1;
        auto it = std::lower_bound(m_visibleIndices.cbegin(), m_visibleIndices.cend(), wIdx);
        if (it != m_visibleIndices.cend() && *it == wIdx)
            return int(it - m_visibleIndices.cbegin());
        return -1;
    }

    int lo = 0, hi = nRows;
    while (lo < hi) {
        const int mid = lo + ((hi - lo) >> 1);
        const quint64 txIdx = sourceIndex64AtRow(mid);
        const SpiDecodedTransaction tx = m_spiResult.transactionHeaderAt(txIdx);
        if (quint64(tx.firstWordIdx) <= wIdx) lo = mid + 1;
        else hi = mid;
    }
    const int hiRow = qMin(nRows - 1, lo);
    for (int r = hiRow; r >= 0; --r) {
        const SpiDecodedTransaction tx = m_spiResult.transactionHeaderAt(sourceIndex64AtRow(r));
        if (wordIndex >= tx.firstWordIdx && wordIndex < tx.firstWordIdx + tx.wordCount)
            return r;
        if (tx.firstWordIdx + tx.wordCount <= wordIndex && r < hiRow - 4)
            break;
    }
    return -1;
}

int ProtocolTableModel::findRowForBusFrame(int frameIndex) const
{
    if (!isGenericBusKind(m_busKind) || frameIndex < 0 || quint64(frameIndex) >= m_busResult.frameCount())
        return -1;
    const quint64 target = quint64(frameIndex);
    if (m_useIdentityMap)
        return (frameIndex < m_identityRowCount) ? frameIndex : -1;
    auto it = std::lower_bound(m_visibleIndices.cbegin(), m_visibleIndices.cend(), target);
    if (it != m_visibleIndices.cend() && *it == target)
        return int(it - m_visibleIndices.cbegin());
    return -1;
}

bool ProtocolTableModel::rowMatchesFilter(int row, const QString &needle) const
{
    const quint64 idx = sourceIndex64AtRow(row);
    if (idx == std::numeric_limits<quint64>::max()) return false;
    if (needle.isEmpty()) return true;
    if (isGenericBusKind(m_busKind)) {
        if (idx >= m_busResult.frameCount()) return false;
        const BusDecodedFrame f = m_busResult.frameAt(idx);
        return f.typeTag.contains(needle, Qt::CaseInsensitive) ||
               f.idText.contains(needle, Qt::CaseInsensitive) ||
               f.dataText.contains(needle, Qt::CaseInsensitive) ||
               f.detailText.contains(needle, Qt::CaseInsensitive) ||
               f.statusText.contains(needle, Qt::CaseInsensitive);
    }
    if (m_busKind == ProtocolBusKind::Spi) {
        if (m_packetView) {
            const SpiDecodedTransaction tx = m_spiResult.transactionHeaderAt(idx);
            const QString mosiHex = m_spiCfg.hasMosi() ? m_spiResult.formatTxData(idx, true, SerialDisplayRadix::Hex, m_spiCfg.wordBits, 4096) : QString();
            const QString misoHex = m_spiCfg.hasMiso() ? m_spiResult.formatTxData(idx, false, SerialDisplayRadix::Hex, m_spiCfg.wordBits, 4096) : QString();
            const QString asc = m_spiResult.formatTxAscii(idx, m_spiCfg.hasMosi(), m_spiCfg.hasMiso(), m_spiCfg.wordBits, 4096);
            if ((m_spiCfg.hasMosi() && mosiHex.contains(needle, Qt::CaseInsensitive)) ||
                (m_spiCfg.hasMiso() && misoHex.contains(needle, Qt::CaseInsensitive)) ||
                asc.contains(needle, Qt::CaseInsensitive) ||
                tx.statusText.contains(needle, Qt::CaseInsensitive))
                return true;
            if (m_spiCfg.radix != SerialDisplayRadix::Hex) {
                if (m_spiCfg.hasMosi() && m_spiResult.formatTxData(idx, true, m_spiCfg.radix, m_spiCfg.wordBits, 4096).contains(needle, Qt::CaseInsensitive))
                    return true;
                if (m_spiCfg.hasMiso() && m_spiResult.formatTxData(idx, false, m_spiCfg.radix, m_spiCfg.wordBits, 4096).contains(needle, Qt::CaseInsensitive))
                    return true;
            }
            return false;
        }
        const SpiDecodedWord w = m_spiResult.wordAt(idx);
        return (w.hasMosi && w.formatMosi(SerialDisplayRadix::Hex, m_spiCfg.wordBits).contains(needle, Qt::CaseInsensitive)) ||
               (w.hasMiso && w.formatMiso(SerialDisplayRadix::Hex, m_spiCfg.wordBits).contains(needle, Qt::CaseInsensitive)) ||
               (m_spiCfg.radix != SerialDisplayRadix::Hex && w.hasMosi &&
                w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits).contains(needle, Qt::CaseInsensitive)) ||
               (m_spiCfg.radix != SerialDisplayRadix::Hex && w.hasMiso &&
                w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits).contains(needle, Qt::CaseInsensitive)) ||
               w.asciiPairText(m_spiCfg.wordBits).contains(needle, Qt::CaseInsensitive) ||
               w.statusText().contains(needle, Qt::CaseInsensitive);
    }
    if (m_packetView) {
        const QString hexStr = m_result.formatPacketHex(idx, m_cfg.dataBits, 4096);
        const QString ascStr = m_result.formatPacketAscii(idx, 4096);
        if (hexStr.contains(needle, Qt::CaseInsensitive) ||
            ascStr.contains(needle, Qt::CaseInsensitive))
            return true;
        if (m_cfg.decodeModbusRtu &&
            m_result.formatPacketModbus(idx).contains(needle, Qt::CaseInsensitive))
            return true;
        return false;
    }
    const SerialDecodedFrame f = m_result.frameAt(idx);
    return f.formatValue(SerialDisplayRadix::Hex, m_cfg.dataBits).contains(needle, Qt::CaseInsensitive) ||
           f.asciiChar().contains(needle, Qt::CaseInsensitive);
}

// ============================================================================
// ProtocolPanel
// ============================================================================

ProtocolPanel::ProtocolPanel(QWidget *parent)
    : QWidget(parent)
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(2);

    auto *bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("protocolControlStrip"));
    bar->setMaximumHeight(26);
    auto *barLay = new QHBoxLayout(bar);
    barLay->setContentsMargins(4, 1, 4, 1);
    barLay->setSpacing(6);

    auto *viewWrap = new QWidget(bar);
    auto *viewLay = new QHBoxLayout(viewWrap);
    viewLay->setContentsMargins(0, 0, 0, 0);
    viewLay->setSpacing(0);
    auto *viewGroup = new QButtonGroup(viewWrap);
    static const char *kViewLabels[] = {"按报文", "按字节"};
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kViewLabels[i]), viewWrap);
        btn->setObjectName(QStringLiteral("protocolViewModeBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(segBtnStyle(size_t(i), 2));
        viewGroup->addButton(btn, i);
        viewLay->addWidget(btn);
        m_viewModeBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            m_packetView = (i == 0);
            rebuildTable();
        });
    }
    m_viewModeBtns[0]->setChecked(true);
    barLay->addWidget(viewWrap);

    m_busFilterWrap = new QWidget(bar);
    auto *bfLay = new QHBoxLayout(m_busFilterWrap);
    bfLay->setContentsMargins(0, 0, 0, 0);
    bfLay->setSpacing(0);
    auto *bfGroup = new QButtonGroup(m_busFilterWrap);
    static const char *kBusLabels[] = {"全部", "TX", "RX"};
    for (int i = 0; i < 3; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kBusLabels[i]), m_busFilterWrap);
        btn->setObjectName(QStringLiteral("protocolBusFilterBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(segBtnStyle(size_t(i), 3));
        bfGroup->addButton(btn, i);
        bfLay->addWidget(btn);
        m_busFilterBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            m_busFilter = i;
            rebuildTable();
        });
    }
    m_busFilterBtns[0]->setChecked(true);
    m_busFilterWrap->hide();
    barLay->addWidget(m_busFilterWrap);

    m_errorsOnlyCheck = new QCheckBox(QStringLiteral("仅看错误"), bar);
    m_errorsOnlyCheck->setObjectName(QStringLiteral("protocolErrorsOnlyCheck"));
    connect(m_errorsOnlyCheck, &QCheckBox::toggled, this, &ProtocolPanel::rebuildTable);
    barLay->addWidget(m_errorsOnlyCheck);

    m_searchDebounceTimer.setSingleShot(true);
    m_searchDebounceTimer.setInterval(150);
    connect(&m_searchDebounceTimer, &QTimer::timeout, this, &ProtocolPanel::rebuildTable);

    m_searchEdit = new QLineEdit(bar);
    m_searchEdit->setObjectName(QStringLiteral("protocolSearchEdit"));
    m_searchEdit->setPlaceholderText(QStringLiteral("搜索 HEX / ASCII"));
    m_searchEdit->setMinimumWidth(68);
    m_searchEdit->setMaximumWidth(148);
    m_searchEdit->setStyleSheet(QStringLiteral(
        "QLineEdit { background:#0D131D; color:#DCE7F3; border:1px solid #35475E;"
        " border-radius:2px; padding:1px 5px; font-size:11px; min-height:18px; }"
        "QLineEdit:focus { border-color:#39A5C8; }"));
    connect(m_searchEdit, &QLineEdit::textChanged, this, [this]() {
        if (m_model.totalSourceCount() <= 5000ULL)
            rebuildTable();
        else
            m_searchDebounceTimer.start();
    });
    barLay->addWidget(m_searchEdit);

    m_searchPrevBtn = new QPushButton(QStringLiteral("上条"), bar);
    m_searchNextBtn = new QPushButton(QStringLiteral("下条"), bar);
    for (auto *b : {m_searchPrevBtn, m_searchNextBtn}) {
        b->setStyleSheet(QStringLiteral(
            "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
            " border-radius:2px; padding:1px 6px; font-size:11px; min-height:18px; }"
            "QPushButton:hover { border-color:#39A5C8; color:#EAF6FC; }"));
    }
    connect(m_searchPrevBtn, &QPushButton::clicked, this, [this]() { stepSearch(-1); });
    connect(m_searchNextBtn, &QPushButton::clicked, this, [this]() { stepSearch(1); });
    barLay->addWidget(m_searchPrevBtn);
    barLay->addWidget(m_searchNextBtn);

    m_summaryLabel = new QLabel(QStringLiteral("未解码"), bar);
    m_summaryLabel->setObjectName(QStringLiteral("protocolSummaryLabel"));
    m_summaryLabel->setMinimumWidth(0);
    m_summaryLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
    barLay->addWidget(m_summaryLabel, 1);

    m_exportBtn = new QPushButton(QStringLiteral("导出结果"), bar);
    m_exportBtn->setObjectName(QStringLiteral("protocolExportBtn"));
    m_exportBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:1px 8px; font-size:11px; min-height:18px; }"
        "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; }"
        "QPushButton::menu-indicator { subcontrol-position:right center; subcontrol-origin:padding; right:3px; }"));
    m_exportMenu = new QMenu(m_exportBtn);
    m_exportMenu->setStyleSheet(QStringLiteral(
        "QMenu { background:#141C28; color:#DCE7F3; border:1px solid #35475E; font-size:11px; }"
        "QMenu::item { padding:5px 18px 5px 12px; }"
        "QMenu::item:selected { background:#1B455F; color:#EAF6FC; }"
        "QMenu::item:disabled { color:#5E6D80; }"
        "QMenu::separator { height:1px; background:#2B3B4E; margin:3px 6px; }"));
    m_actExportAll = m_exportMenu->addAction(QStringLiteral("导出全部结果 (CSV)..."), this, &ProtocolPanel::exportCsv);
    m_actExportFiltered = m_exportMenu->addAction(QStringLiteral("导出当前筛选结果 (CSV)..."), this, &ProtocolPanel::exportFilteredCsv);
    m_actExportErrors = m_exportMenu->addAction(QStringLiteral("仅导出错误记录 (CSV)..."), this, &ProtocolPanel::exportErrorsCsv);
    m_exportMenu->addSeparator();
    m_actExportReport = m_exportMenu->addAction(QStringLiteral("导出协议诊断报告 (TXT)..."), this, &ProtocolPanel::exportReportTxt);
    connect(m_exportMenu, &QMenu::aboutToShow, this, &ProtocolPanel::refreshExportMenuState);
    m_exportBtn->setMenu(m_exportMenu);
    barLay->addWidget(m_exportBtn);
    root->addWidget(bar);

    m_table = new QTableView(this);
    m_table->setObjectName(QStringLiteral("protocolTable"));
    m_table->setModel(&m_model);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->verticalHeader()->setVisible(false);
    m_table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_table->verticalHeader()->setDefaultSectionSize(22);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setAlternatingRowColors(true);
    m_table->setWordWrap(false);
    m_table->setStyleSheet(QStringLiteral(
        "QTableView { font-family:\"Consolas\", \"Microsoft YaHei\"; font-size:11px; }"
        "QTableView::item:selected { background:#1B455F; color:#EAF6FC; }"));
    m_table->setMinimumHeight(80);
    m_table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    root->addWidget(m_table, 1);

    connect(m_table, &QTableView::clicked, this, [this](const QModelIndex &idx) {
        if (m_syncing || !idx.isValid()) return;
        emitJumpForRow(idx.row());
    });

    m_lastSizedPacketView = !m_packetView;
    rebuildTable();
}

ProtocolPanel::~ProtocolPanel()
{
    m_searchDebounceTimer.stop();
    if (m_filterCancel)
        m_filterCancel->store(true, std::memory_order_relaxed);
}

void ProtocolPanel::setPacketView(bool packetView)
{
    m_packetView = packetView;
    if (m_viewModeBtns[packetView ? 0 : 1])
        m_viewModeBtns[packetView ? 0 : 1]->setChecked(true);
    rebuildTable();
}

void ProtocolPanel::setErrorsOnly(bool errorsOnly)
{
    if (m_errorsOnlyCheck)
        m_errorsOnlyCheck->setChecked(errorsOnly);
}

bool ProtocolPanel::isErrorsOnly() const
{
    return m_errorsOnlyCheck && m_errorsOnlyCheck->isChecked();
}

bool ProtocolPanel::hasExportableData() const
{
    if (isGenericBusKind(m_activeBus))
        return m_model.busResult().hasAnyFrames();
    return (m_activeBus == ProtocolBusKind::Spi)
        ? m_model.spiResult().hasAnyWords()
        : m_model.result().hasAnyFrames();
}

void ProtocolPanel::refreshExportMenuState()
{
    const bool isSpi = (m_activeBus == ProtocolBusKind::Spi);
    const bool hasData = hasExportableData();
    const quint64 totalRows = m_model.totalSourceCount();
    const quint64 errCnt = isGenericBusKind(m_activeBus)
        ? m_model.busResult().totalErrorFrameCount()
        : (isSpi ? m_model.spiResult().totalErrorWordCount()
                 : m_model.result().totalErrorFrameCount());
    if (m_actExportAll) {
        m_actExportAll->setEnabled(hasData);
        m_actExportAll->setText(hasData
            ? QStringLiteral("导出全部结果 (CSV, 共 %1 条)...").arg(totalRows)
            : QStringLiteral("导出全部结果 (CSV)..."));
    }
    if (m_actExportFiltered) {
        const bool filtered = hasData && m_model.isFiltered();
        const int matched = m_model.rowCount();
        m_actExportFiltered->setEnabled(filtered && matched > 0);
        m_actExportFiltered->setText(filtered
            ? QStringLiteral("导出当前筛选结果 (CSV, %1 条)...").arg(matched)
            : QStringLiteral("导出当前筛选结果 (CSV, 未筛选)"));
    }
    if (m_actExportErrors) {
        m_actExportErrors->setEnabled(hasData && errCnt > 0);
        m_actExportErrors->setText(errCnt > 0
            ? QStringLiteral("仅导出错误记录 (CSV, %1 条异常)...").arg(errCnt)
            : QStringLiteral("仅导出错误记录 (CSV, 无异常)"));
    }
    if (m_actExportReport)
        m_actExportReport->setEnabled(hasData);
}

void ProtocolPanel::showExportMenu(QWidget *anchor)
{
    if (!m_exportMenu) return;
    if (!hasExportableData()) {
        QMessageBox::information(anchor ? anchor : this,
                                 QStringLiteral("暂无可导出结果"),
                                 QStringLiteral("当前尚无协议解码结果，请先运行解码或等待历史缓存加载完成。"));
        return;
    }
    refreshExportMenuState();
    QWidget *w = anchor ? anchor : static_cast<QWidget *>(m_exportBtn);
    if (w)
        m_exportMenu->exec(w->mapToGlobal(QPoint(0, w->height())));
    else
        m_exportMenu->exec(QCursor::pos());
}

void ProtocolPanel::setActiveBusMode(ProtocolBusKind bus)
{
    m_activeBus = bus;
    updateToolbarForBus();
    if (isGenericBusKind(bus)) {
        if (m_exportBtn) m_exportBtn->setEnabled(m_model.busResult().hasAnyFrames());
        if (m_summaryLabel && !m_busEnabled && !m_model.busResult().hasAnyFrames()) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
            m_summaryLabel->setText(QStringLiteral("未启用 %1 解码").arg(BusProtocolDecoders::busDisplayName(bus)));
        }
    } else if (bus == ProtocolBusKind::Spi) {
        if (m_exportBtn) m_exportBtn->setEnabled(m_model.spiResult().hasAnyWords());
        if (m_summaryLabel && !m_spiCfg.enabled && !m_model.spiResult().hasAnyWords()) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
            m_summaryLabel->setText(QStringLiteral("未启用 SPI 解码"));
        }
    } else {
        if (m_exportBtn) m_exportBtn->setEnabled(m_model.result().hasAnyFrames());
        if (m_summaryLabel && !m_cfg.enabled && !m_model.result().hasAnyFrames()) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
            m_summaryLabel->setText(QStringLiteral("未启用协议解码"));
        }
    }
    rebuildTable();
}

void ProtocolPanel::setBaseEpochNs(qint64 epochNs)
{
    m_baseEpochNs = epochNs;
    m_model.setBaseEpochNs(epochNs);
}

void ProtocolPanel::refreshDisplayTimeZone()
{
    m_model.refreshDisplayTimeZone();
}

void ProtocolPanel::updateSummaryText(const QString &overrideStatus)
{
    if (!m_summaryLabel) return;
    if (isGenericBusKind(m_activeBus)) {
        const auto &result = m_model.busResult();
        const quint64 totalCnt = result.frameCount();
        const quint64 errCnt = result.totalErrorFrameCount();
        const QString busName = BusProtocolDecoders::busDisplayName(m_activeBus);
        if (!m_busEnabled && !result.hasAnyFrames()) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
            m_summaryLabel->setText(QStringLiteral("未启用 %1 解码").arg(busName));
        } else if (result.overviewTooCoarse) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#E8B66D; font-size:11px;"));
            m_summaryLabel->setText(result.summaryNote.isEmpty()
                ? QStringLiteral("当前视窗处于降采样概览态，请放大视窗或点击“全记录后台解码”")
                : result.summaryNote);
        } else {
            QString txt = result.summaryNote.isEmpty()
                ? QStringLiteral("%1：共 %2 条 · 异常 %3").arg(busName).arg(totalCnt).arg(errCnt)
                : (result.isPaged()
                    ? QStringLiteral("%1：共 %2 条 · 异常 %3 · %4").arg(busName).arg(totalCnt).arg(errCnt).arg(result.summaryNote)
                    : result.summaryNote);
            if (!overrideStatus.isEmpty()) txt += QStringLiteral(" · %1").arg(overrideStatus);
            if (m_model.isDisplayCapped())
                txt += QStringLiteral("（表显上限 5000 万行，可用搜索/CSV 导出全量）");
            else if (m_model.isFilterTruncated())
                txt += QStringLiteral("（筛选上限 200 万行）");
            const char *col = errCnt > 0 ? "#E07A84" : "#65C69F";
            m_summaryLabel->setStyleSheet(QStringLiteral("color:%1; font-size:11px;").arg(QLatin1String(col)));
            m_summaryLabel->setText(txt);
        }
        if (m_exportBtn) m_exportBtn->setEnabled(result.hasAnyFrames());
        return;
    }
    if (m_activeBus == ProtocolBusKind::Spi) {
        const auto &result = m_model.spiResult();
        const quint64 errCnt = result.totalErrorWordCount();
        if (!m_spiCfg.enabled) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
            m_summaryLabel->setText(QStringLiteral("未启用 SPI 解码"));
        } else if (result.overviewTooCoarse) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#E8B66D; font-size:11px;"));
            m_summaryLabel->setText(result.summaryNote.isEmpty()
                ? QStringLiteral("当前视窗处于降采样概览态，请放大视窗或点击“全记录后台解码”")
                : result.summaryNote);
        } else {
            QString txt = QStringLiteral("共 %1 笔事务 / %2 字 · 异常 %3")
                .arg(result.transactionCount()).arg(result.wordCount()).arg(errCnt);
            if (result.samplesPerSclk > 0.0)
                txt += QStringLiteral(" · %1 点/clk").arg(result.samplesPerSclk, 0, 'f', 1);
            const QString note = !overrideStatus.isEmpty() ? overrideStatus : result.summaryNote;
            if (!note.isEmpty())
                txt += QStringLiteral(" · %1").arg(note);
            if (m_model.isDisplayCapped())
                txt += QStringLiteral("（表显上限 5000 万行，可用搜索/CSV 导出全量）");
            else if (m_model.isFilterTruncated())
                txt += QStringLiteral("（筛选上限 200 万行）");
            const char *col = errCnt > 0 ? "#E07A84"
                : (result.samplesPerSclk > 0.0 && result.samplesPerSclk < 4.0) ? "#E8B66D" : "#65C69F";
            m_summaryLabel->setStyleSheet(QStringLiteral("color:%1; font-size:11px;").arg(QLatin1String(col)));
            m_summaryLabel->setText(txt);
        }
        if (m_exportBtn) m_exportBtn->setEnabled(result.hasAnyWords());
        return;
    }

    const auto &result = m_model.result();
    const quint64 errCnt = result.totalErrorFrameCount();
    if (!m_cfg.enabled) {
        m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
        m_summaryLabel->setText(QStringLiteral("未启用协议解码"));
    } else if (result.overviewTooCoarse) {
        m_summaryLabel->setStyleSheet(QStringLiteral("color:#E8B66D; font-size:11px;"));
        m_summaryLabel->setText(QStringLiteral("当前视窗处于降采样概览态，请放大视窗或点击“全记录后台解码”"));
    } else {
        QString txt = QStringLiteral("%1 包 · %2 字节 · %3 错")
            .arg(result.packetCount()).arg(result.frameCount()).arg(errCnt);
        if (result.samplesPerBit > 0.0)
            txt += QStringLiteral(" · %1 点/bit").arg(result.samplesPerBit, 0, 'f', 1);
        const QString note = !overrideStatus.isEmpty() ? overrideStatus : result.summaryNote;
        if (!note.isEmpty())
            txt += QStringLiteral(" · %1").arg(note);
        if (m_model.isDisplayCapped())
            txt += QStringLiteral("（表显上限 5000 万行，可用搜索/CSV 导出全量）");
        else if (m_model.isFilterTruncated())
            txt += QStringLiteral("（筛选上限 200 万行）");
        const char *col = errCnt > 0 ? "#E07A84"
            : (result.samplesPerBit > 0.0 && result.samplesPerBit < 4.0) ? "#E8B66D" : "#65C69F";
        m_summaryLabel->setStyleSheet(QStringLiteral("color:%1; font-size:11px;").arg(QLatin1String(col)));
        m_summaryLabel->setText(txt);
    }
    if (m_exportBtn) m_exportBtn->setEnabled(result.hasAnyFrames());
}

void ProtocolPanel::refreshStreamingProgress(const QString &statusNote)
{
    m_model.refreshStreamingCounts();
    updateSummaryText(statusNote);
}

void ProtocolPanel::updateToolbarForBus()
{
    const bool genericBus = isGenericBusKind(m_activeBus);
    if (m_viewModeBtns[0]) m_viewModeBtns[0]->setVisible(!genericBus);
    if (m_viewModeBtns[1]) m_viewModeBtns[1]->setVisible(!genericBus);
    if (genericBus) {
        if (m_busFilterWrap) m_busFilterWrap->setVisible(false);
        if (m_searchEdit) m_searchEdit->setPlaceholderText(QStringLiteral("搜索 ID / Label / 数据 / 状态"));
        return;
    }
    if (m_activeBus == ProtocolBusKind::Spi) {
        if (m_viewModeBtns[0]) m_viewModeBtns[0]->setText(QStringLiteral("按事务"));
        if (m_viewModeBtns[1]) m_viewModeBtns[1]->setText(QStringLiteral("按字"));
        if (m_busFilterWrap) m_busFilterWrap->setVisible(false);
        if (m_searchEdit) m_searchEdit->setPlaceholderText(QStringLiteral("搜索 MOSI / MISO / ASCII"));
    } else {
        if (m_viewModeBtns[0]) m_viewModeBtns[0]->setText(QStringLiteral("按报文"));
        if (m_viewModeBtns[1]) m_viewModeBtns[1]->setText(QStringLiteral("按字节"));
        if (m_busFilterWrap) m_busFilterWrap->setVisible(m_cfg.hasRxBus());
        if (m_searchEdit) m_searchEdit->setPlaceholderText(QStringLiteral("搜索 HEX / ASCII"));
    }
}

void ProtocolPanel::updateColumnVisibility()
{
    if (!m_table) return;
    if (m_activeBus == ProtocolBusKind::Spi) {
        m_table->setColumnHidden(3, !m_spiCfg.hasMosi());
        m_table->setColumnHidden(4, !m_spiCfg.hasMiso());
    } else {
        m_table->setColumnHidden(3, false);
        m_table->setColumnHidden(4, false);
    }
}

void ProtocolPanel::setDecodeResult(const SerialDecoderConfig &cfg, const SerialDecodeResult &result)
{
    m_searchDebounceTimer.stop();
    if (m_filterCancel) m_filterCancel->store(true, std::memory_order_relaxed);
    m_filteringInFlight = false;

    m_activeBus = ProtocolBusKind::Serial;
    m_cfg = cfg;
    updateToolbarForBus();
    const bool dual = cfg.hasRxBus();
    m_busFilterWrap->setVisible(dual);
    if (!dual) {
        m_busFilter = 0;
        m_busFilterBtns[0]->setChecked(true);
    }

    const QString filter = m_searchEdit ? m_searchEdit->text().trimmed() : QString();
    const bool errorsOnly = m_errorsOnlyCheck && m_errorsOnlyCheck->isChecked();
    const bool unfiltered = filter.isEmpty() && !errorsOnly && (m_busFilter == 0);
    const quint64 totalRows = m_packetView ? result.packetCount() : result.frameCount();

    m_syncing = true;
    if (unfiltered || totalRows <= kSyncFilterThreshold) {
        m_model.setDataAndFilter(m_cfg, result, m_packetView, m_busFilter, errorsOnly, filter);
    } else {
        m_model.setDataIdentity(m_cfg, result, m_packetView, m_busFilter, errorsOnly);
        startAsyncFilter(++m_filterJobId, filter);
    }
    applyColumnSizing();
    m_syncing = false;
    updateSummaryText(m_filteringInFlight ? QStringLiteral("正在后台筛选...") : QString());
}

void ProtocolPanel::setSpiDecodeResult(const SpiDecoderConfig &cfg, const SpiDecodeResult &result)
{
    m_searchDebounceTimer.stop();
    if (m_filterCancel) m_filterCancel->store(true, std::memory_order_relaxed);
    m_filteringInFlight = false;

    m_activeBus = ProtocolBusKind::Spi;
    m_spiCfg = cfg;
    updateToolbarForBus();

    const QString filter = m_searchEdit ? m_searchEdit->text().trimmed() : QString();
    const bool errorsOnly = m_errorsOnlyCheck && m_errorsOnlyCheck->isChecked();
    const bool unfiltered = filter.isEmpty() && !errorsOnly;
    const quint64 totalRows = m_packetView ? result.transactionCount() : result.wordCount();

    m_syncing = true;
    if (unfiltered || totalRows <= kSyncFilterThreshold) {
        m_model.setSpiDataAndFilter(m_spiCfg, result, m_packetView, errorsOnly, filter);
    } else {
        m_model.setSpiDataIdentity(m_spiCfg, result, m_packetView, errorsOnly);
        startAsyncFilter(++m_filterJobId, filter);
    }
    applyColumnSizing();
    m_syncing = false;
    updateSummaryText(m_filteringInFlight ? QStringLiteral("正在后台筛选...") : QString());
}

void ProtocolPanel::setBusDecodeResult(ProtocolBusKind bus, bool enabled, const BusDecodeResult &result)
{
    m_searchDebounceTimer.stop();
    if (m_filterCancel) m_filterCancel->store(true, std::memory_order_relaxed);
    m_filteringInFlight = false;

    m_activeBus = bus;
    m_busEnabled = enabled;
    updateToolbarForBus();

    const QString filter = m_searchEdit ? m_searchEdit->text().trimmed() : QString();
    const bool errorsOnly = m_errorsOnlyCheck && m_errorsOnlyCheck->isChecked();
    const bool unfiltered = filter.isEmpty() && !errorsOnly;
    const quint64 totalRows = result.frameCount();

    m_syncing = true;
    if (unfiltered || totalRows <= kSyncFilterThreshold) {
        m_model.setBusDataAndFilter(bus, result, errorsOnly, filter);
    } else {
        m_model.setBusDataIdentity(bus, result, errorsOnly);
        startAsyncFilter(++m_filterJobId, filter);
    }
    applyColumnSizing();
    m_syncing = false;
    updateSummaryText(m_filteringInFlight ? QStringLiteral("正在后台筛选...") : QString());
}

void ProtocolPanel::selectBusFrame(int frameIndex)
{
    if (frameIndex < 0) {
        const QSignalBlocker blocker(m_table);
        const QSignalBlocker selBlocker(m_table->selectionModel());
        m_syncing = true;
        m_table->clearSelection();
        m_table->setCurrentIndex(QModelIndex());
        m_syncing = false;
        return;
    }
    const int targetRow = m_model.findRowForBusFrame(frameIndex);
    if (targetRow >= 0 && targetRow < m_model.rowCount()) {
        const QSignalBlocker blocker(m_table);
        const QSignalBlocker selBlocker(m_table->selectionModel());
        m_syncing = true;
        m_table->selectRow(targetRow);
        m_table->scrollTo(m_model.index(targetRow, 0), QAbstractItemView::PositionAtCenter);
        m_syncing = false;
    }
}

void ProtocolPanel::rebuildTable()
{
    m_searchDebounceTimer.stop();
    if (m_filterCancel) m_filterCancel->store(true, std::memory_order_relaxed);
    m_filteringInFlight = false;

    const QString filter = m_searchEdit ? m_searchEdit->text().trimmed() : QString();
    const bool errorsOnly = m_errorsOnlyCheck && m_errorsOnlyCheck->isChecked();

    m_syncing = true;
    if (isGenericBusKind(m_activeBus)) {
        const auto res = m_model.busResult();
        const bool unfiltered = filter.isEmpty() && !errorsOnly;
        if (unfiltered || res.frameCount() <= kSyncFilterThreshold) {
            m_model.setBusDataAndFilter(m_activeBus, res, errorsOnly, filter);
        } else {
            m_model.setBusDataIdentity(m_activeBus, res, errorsOnly);
            startAsyncFilter(++m_filterJobId, filter);
        }
    } else if (m_activeBus == ProtocolBusKind::Spi) {
        const auto &res = m_model.spiResult();
        const bool unfiltered = filter.isEmpty() && !errorsOnly;
        const quint64 totalRows = m_packetView ? res.transactionCount() : res.wordCount();
        if (unfiltered || totalRows <= kSyncFilterThreshold) {
            m_model.setSpiDataAndFilter(m_spiCfg, res, m_packetView, errorsOnly, filter);
        } else {
            m_model.setSpiDataIdentity(m_spiCfg, res, m_packetView, errorsOnly);
            startAsyncFilter(++m_filterJobId, filter);
        }
    } else {
        const auto &res = m_model.result();
        const bool unfiltered = filter.isEmpty() && !errorsOnly && (m_busFilter == 0);
        const quint64 totalRows = m_packetView ? res.packetCount() : res.frameCount();
        if (unfiltered || totalRows <= kSyncFilterThreshold) {
            m_model.setDataAndFilter(m_cfg, res, m_packetView, m_busFilter, errorsOnly, filter);
        } else {
            m_model.setDataIdentity(m_cfg, res, m_packetView, m_busFilter, errorsOnly);
            startAsyncFilter(++m_filterJobId, filter);
        }
    }
    applyColumnSizing();
    m_syncing = false;
    if (m_filteringInFlight)
        updateSummaryText(QStringLiteral("正在后台筛选..."));
    else
        updateSummaryText();
}

void ProtocolPanel::startAsyncFilter(quint64 jobId, const QString &filterText)
{
    auto cancel = std::make_shared<std::atomic_bool>(false);
    m_filterCancel = cancel;
    m_filteringInFlight = true;

    const ProtocolBusKind bus = m_activeBus;
    const bool packetView = m_packetView;
    const int busFilter = m_busFilter;
    const bool errorsOnly = m_errorsOnlyCheck && m_errorsOnlyCheck->isChecked();
    QPointer<ProtocolPanel> self(this);

    if (isGenericBusKind(bus)) {
        const BusDecodeResult res = m_model.busResult();
        QtConcurrent::run(ScopeThreadPools::computePool(),
                          [self, jobId, res, errorsOnly, filterText, cancel]() {
            QVector<quint64> matched;
            bool truncated = false;
            const bool ok = runFilterSyncOrAsyncBus(res, errorsOnly, filterText,
                                                    matched, truncated, cancel.get());
            if (!ok || !self) return;
            QMetaObject::invokeMethod(self, [self, jobId, matched, truncated]() mutable {
                if (!self || self->m_filterJobId != jobId) return;
                self->m_filteringInFlight = false;
                self->m_syncing = true;
                self->m_model.applyFilteredIndices(std::move(matched), truncated);
                self->m_syncing = false;
                self->updateSummaryText();
            }, Qt::QueuedConnection);
        });
        return;
    }

    if (bus == ProtocolBusKind::Spi) {
        const SpiDecoderConfig cfg = m_spiCfg;
        const SpiDecodeResult res = m_model.spiResult();
        QtConcurrent::run(ScopeThreadPools::computePool(),
                          [self, jobId, cfg, res, packetView, errorsOnly, filterText, cancel]() {
            QVector<quint64> matched;
            bool truncated = false;
            const bool ok = runFilterSyncOrAsyncSpi(cfg, res, packetView, errorsOnly,
                                                    filterText, matched, truncated, cancel.get());
            if (!ok || !self) return;
            QMetaObject::invokeMethod(self, [self, jobId, matched, truncated]() mutable {
                if (!self || self->m_filterJobId != jobId) return;
                self->m_filteringInFlight = false;
                self->m_syncing = true;
                self->m_model.applyFilteredIndices(std::move(matched), truncated);
                self->m_syncing = false;
                self->updateSummaryText();
            }, Qt::QueuedConnection);
        });
        return;
    }

    const SerialDecoderConfig cfg = m_cfg;
    const SerialDecodeResult res = m_model.result();
    QtConcurrent::run(ScopeThreadPools::computePool(),
                      [self, jobId, cfg, res, packetView, busFilter, errorsOnly, filterText, cancel]() {
        QVector<quint64> matched;
        bool truncated = false;
        const bool ok = runFilterSyncOrAsyncSerial(cfg, res, packetView, busFilter, errorsOnly,
                                                   filterText, matched, truncated, cancel.get());
        if (!ok || !self) return;
        QMetaObject::invokeMethod(self, [self, jobId, matched, truncated]() mutable {
            if (!self || self->m_filterJobId != jobId) return;
            self->m_filteringInFlight = false;
            self->m_syncing = true;
            self->m_model.applyFilteredIndices(std::move(matched), truncated);
            self->m_syncing = false;
            self->updateSummaryText();
        }, Qt::QueuedConnection);
    });
}

void ProtocolPanel::applyColumnSizing()
{
    if (m_lastSizedPacketView == m_packetView && m_lastSizedBus == m_activeBus) {
        updateColumnVisibility();
        return;
    }
    m_lastSizedPacketView = m_packetView;
    m_lastSizedBus = m_activeBus;
    auto *hh = m_table->horizontalHeader();
    hh->setStretchLastSection(false);
    if (isGenericBusKind(m_activeBus)) {
        hh->setSectionResizeMode(0, QHeaderView::Interactive);
        hh->setSectionResizeMode(1, QHeaderView::Interactive);
        hh->setSectionResizeMode(2, QHeaderView::Interactive);
        hh->setSectionResizeMode(3, QHeaderView::Interactive);
        hh->setSectionResizeMode(4, QHeaderView::Interactive);
        hh->setSectionResizeMode(5, QHeaderView::Stretch);
        hh->setSectionResizeMode(6, QHeaderView::Interactive);
        m_table->setColumnWidth(0, 52);
        m_table->setColumnWidth(1, 108);
        m_table->setColumnWidth(2, 82);
        m_table->setColumnWidth(3, 120);
        m_table->setColumnWidth(4, 150);
        m_table->setColumnWidth(6, 92);
        updateColumnVisibility();
        return;
    }
    if (m_activeBus == ProtocolBusKind::Spi) {
        if (m_packetView) {
            hh->setSectionResizeMode(0, QHeaderView::Interactive);
            hh->setSectionResizeMode(1, QHeaderView::Interactive);
            hh->setSectionResizeMode(2, QHeaderView::Interactive);
            hh->setSectionResizeMode(3, QHeaderView::Stretch);
            hh->setSectionResizeMode(4, QHeaderView::Stretch);
            hh->setSectionResizeMode(5, QHeaderView::Interactive);
            hh->setSectionResizeMode(6, QHeaderView::Interactive);
            m_table->setColumnWidth(0, 56);
            m_table->setColumnWidth(1, 108);
            m_table->setColumnWidth(2, 54);
            m_table->setColumnWidth(5, 150);
            m_table->setColumnWidth(6, 78);
        } else {
            hh->setSectionResizeMode(0, QHeaderView::Interactive);
            hh->setSectionResizeMode(1, QHeaderView::Stretch);
            hh->setSectionResizeMode(2, QHeaderView::Interactive);
            hh->setSectionResizeMode(3, QHeaderView::Interactive);
            hh->setSectionResizeMode(4, QHeaderView::Interactive);
            hh->setSectionResizeMode(5, QHeaderView::Interactive);
            hh->setSectionResizeMode(6, QHeaderView::Interactive);
            m_table->setColumnWidth(0, 62);
            m_table->setColumnWidth(2, 56);
            m_table->setColumnWidth(3, 88);
            m_table->setColumnWidth(4, 88);
            m_table->setColumnWidth(5, 72);
            m_table->setColumnWidth(6, 92);
        }
        updateColumnVisibility();
        return;
    }

    if (m_packetView) {
        hh->setSectionResizeMode(0, QHeaderView::Interactive);
        hh->setSectionResizeMode(1, QHeaderView::Interactive);
        hh->setSectionResizeMode(2, QHeaderView::Interactive);
        hh->setSectionResizeMode(3, QHeaderView::Interactive);
        hh->setSectionResizeMode(4, QHeaderView::Stretch);
        hh->setSectionResizeMode(5, QHeaderView::Interactive);
        hh->setSectionResizeMode(6, QHeaderView::Interactive);
        m_table->setColumnWidth(0, 62);
        m_table->setColumnWidth(1, 108);
        m_table->setColumnWidth(2, 48);
        m_table->setColumnWidth(3, 56);
        m_table->setColumnWidth(5, 160);
        m_table->setColumnWidth(6, 78);
    } else {
        hh->setSectionResizeMode(0, QHeaderView::Interactive);
        hh->setSectionResizeMode(1, QHeaderView::Stretch);
        hh->setSectionResizeMode(2, QHeaderView::Interactive);
        hh->setSectionResizeMode(3, QHeaderView::Interactive);
        hh->setSectionResizeMode(4, QHeaderView::Interactive);
        hh->setSectionResizeMode(5, QHeaderView::Interactive);
        hh->setSectionResizeMode(6, QHeaderView::Interactive);
        m_table->setColumnWidth(0, 64);
        m_table->setColumnWidth(2, 48);
        m_table->setColumnWidth(3, 72);
        m_table->setColumnWidth(4, 62);
        m_table->setColumnWidth(5, 62);
        m_table->setColumnWidth(6, 92);
    }
    updateColumnVisibility();
}

void ProtocolPanel::emitJumpForRow(int row)
{
    const quint64 srcIdx = m_model.sourceIndex64AtRow(row);
    if (srcIdx == std::numeric_limits<quint64>::max()) return;
    if (isGenericBusKind(m_activeBus)) {
        const auto &res = m_model.busResult();
        if (srcIdx < res.frameCount()) {
            const BusDecodedFrame f = res.frameAt(srcIdx);
            const int fInt = (srcIdx < quint64(std::numeric_limits<int>::max())) ? int(srcIdx) : -1;
            emit jumpToTimeRangeRequested(f.startTimeMs, f.endTimeMs, fInt);
        }
        return;
    }
    if (m_activeBus == ProtocolBusKind::Spi) {
        const auto &res = m_model.spiResult();
        if (m_packetView) {
            if (srcIdx < res.transactionCount()) {
                const SpiDecodedTransaction tx = res.transactionHeaderAt(srcIdx);
                emit jumpToTimeRangeRequested(tx.startTimeMs, tx.endTimeMs, tx.firstWordIdx);
            }
        } else {
            if (srcIdx < res.wordCount()) {
                const SpiDecodedWord w = res.wordAt(srcIdx);
                const int wInt = (srcIdx < quint64(std::numeric_limits<int>::max())) ? int(srcIdx) : -1;
                emit jumpToTimeRangeRequested(w.startTimeMs, w.endTimeMs, wInt);
            }
        }
        return;
    }
    const auto &res = m_model.result();
    if (m_packetView) {
        if (srcIdx < res.packetCount()) {
            const SerialDecodedPacket pkt = res.packetHeaderAt(srcIdx);
            emit jumpToTimeRangeRequested(pkt.startTimeMs, pkt.endTimeMs, pkt.firstFrameIdx);
        }
    } else {
        if (srcIdx < res.frameCount()) {
            const SerialDecodedFrame fr = res.frameAt(srcIdx);
            const int fInt = (srcIdx < quint64(std::numeric_limits<int>::max())) ? int(srcIdx) : -1;
            emit jumpToTimeRangeRequested(fr.startTimeMs, fr.endTimeMs, fInt);
        }
    }
}

void ProtocolPanel::selectFrame(int frameIndex)
{
    const int targetRow = m_model.findRowForFrame(frameIndex);
    if (targetRow >= 0 && targetRow < m_model.rowCount()) {
        const QSignalBlocker blocker(m_table);
        const QSignalBlocker selBlocker(m_table->selectionModel());
        m_syncing = true;
        m_table->selectRow(targetRow);
        m_table->scrollTo(m_model.index(targetRow, 0), QAbstractItemView::PositionAtCenter);
        m_syncing = false;
    }
}

void ProtocolPanel::selectSpiWord(int wordIndex)
{
    if (wordIndex < 0) {
        const QSignalBlocker blocker(m_table);
        const QSignalBlocker selBlocker(m_table->selectionModel());
        m_syncing = true;
        m_table->clearSelection();
        m_table->setCurrentIndex(QModelIndex());
        m_syncing = false;
        return;
    }
    const int targetRow = m_model.findRowForSpiWord(wordIndex);
    if (targetRow >= 0 && targetRow < m_model.rowCount()) {
        const QSignalBlocker blocker(m_table);
        const QSignalBlocker selBlocker(m_table->selectionModel());
        m_syncing = true;
        m_table->selectRow(targetRow);
        m_table->scrollTo(m_model.index(targetRow, 0), QAbstractItemView::PositionAtCenter);
        m_syncing = false;
    }
}

void ProtocolPanel::stepSearch(int direction)
{
    const int n = m_model.rowCount();
    if (n <= 0) return;
    int cur = m_table->currentIndex().isValid() ? m_table->currentIndex().row() : -1;
    if (cur < 0) cur = (direction > 0) ? -1 : 0;
    const int next = (cur + (direction > 0 ? 1 : n - 1)) % n;
    m_table->selectRow(next);
    m_table->scrollTo(m_model.index(next, 0), QAbstractItemView::PositionAtCenter);
    emitJumpForRow(next);
}

static bool exportGenericBusCsvToFile(const BusDecodeResult &res,
                                      qint64 baseEpochNs,
                                      const QString &path,
                                      bool errorsOnly,
                                      const QVector<quint64> *filteredIndices,
                                      QString *errOut,
                                      const std::atomic_bool *cancel = nullptr,
                                      const std::function<void(int percent)> &onProgress = nullptr)
{
    if (path.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("输出路径为空");
        return false;
    }
    const quint64 total = res.frameCount();
    if (total == 0) {
        if (errOut) *errOut = QStringLiteral("无解码数据可导出");
        return false;
    }
    if (errorsOnly && res.totalErrorFrameCount() == 0) {
        if (errOut) *errOut = QStringLiteral("当前解码结果中无异常记录可导出");
        return false;
    }
    if (filteredIndices && filteredIndices->isEmpty()) {
        if (errOut) *errOut = QStringLiteral("当前筛选条件下无匹配数据可导出");
        return false;
    }

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    QByteArray writeBuf("\xEF\xBB\xBF");
    writeBuf.reserve(262144);
    writeBuf.append("Index,StartTime,EndTime,Type,AddressOrID,Data,Detail,Status\r\n");

    auto flushBuf = [&]() -> bool {
        if (writeBuf.isEmpty()) return true;
        const bool ok = (file.write(writeBuf) == writeBuf.size());
        writeBuf.clear();
        return ok;
    };

    quint64 writtenRows = 0;
    auto writeRow = [&](quint64 idx) -> bool {
        if (idx >= total) return true;
        const BusDecodedFrame f = res.frameAt(idx);
        if (errorsOnly && !f.hasError) return true;
        writeBuf.append(QByteArray::number(idx + 1ULL)).append(",\"");
        writeBuf.append(csvEscapeUtf8(formatTimestampMs(f.startTimeMs, baseEpochNs))).append("\",\"");
        writeBuf.append(csvEscapeUtf8(formatTimestampMs(f.endTimeMs, baseEpochNs))).append("\",\"");
        writeBuf.append(csvEscapeUtf8(f.typeTag)).append("\",\"");
        writeBuf.append(csvEscapeUtf8(f.idText)).append("\",\"");
        writeBuf.append(csvEscapeUtf8(f.dataText)).append("\",\"");
        writeBuf.append(csvEscapeUtf8(f.detailText)).append("\",\"");
        writeBuf.append(csvEscapeUtf8(f.statusText)).append("\"\r\n");
        ++writtenRows;
        if (writeBuf.size() >= 245760 && !flushBuf()) {
            if (errOut) *errOut = file.errorString();
            return false;
        }
        return true;
    };

    int lastPct = -1;
    if (filteredIndices) {
        const quint64 nSel = quint64(filteredIndices->size());
        for (quint64 pos = 0; pos < nSel; ++pos) {
            if ((pos & 0x3FFULL) == 0) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    file.cancelWriting();
                    if (errOut) *errOut = QStringLiteral("已取消导出");
                    return false;
                }
                if (onProgress) {
                    const int pct = int((pos * 100ULL) / qMax<quint64>(1ULL, nSel));
                    if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                }
            }
            if (!writeRow(filteredIndices->at(int(pos))))
                return false;
        }
    } else if (errorsOnly && res.store) {
        for (quint64 blk = 0; blk < total; blk += 64ULL) {
            if ((blk & 0x7FFULL) == 0) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    file.cancelWriting();
                    if (errOut) *errOut = QStringLiteral("已取消导出");
                    return false;
                }
                if (onProgress) {
                    const int pct = int((blk * 100ULL) / qMax<quint64>(1ULL, total));
                    if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                }
            }
            const quint64 blkEnd = std::min<quint64>(total, blk + 64ULL);
            if (!res.store->anyErrorInRange(blk, blkEnd))
                continue;
            for (quint64 i = blk; i < blkEnd; ++i) {
                if (!writeRow(i)) return false;
            }
        }
    } else {
        for (quint64 i = 0; i < total; ++i) {
            if ((i & 0x3FFULL) == 0) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    file.cancelWriting();
                    if (errOut) *errOut = QStringLiteral("已取消导出");
                    return false;
                }
                if (onProgress) {
                    const int pct = int((i * 100ULL) / qMax<quint64>(1ULL, total));
                    if (pct != lastPct) { lastPct = pct; onProgress(pct); }
                }
            }
            if (!writeRow(i)) return false;
        }
    }
    if (writtenRows == 0 && (errorsOnly || filteredIndices)) {
        file.cancelWriting();
        if (errOut) *errOut = QStringLiteral("当前条件下无匹配的记录可导出");
        return false;
    }
    if (!flushBuf() || !file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    if (onProgress) onProgress(100);
    return true;
}

static bool exportGenericBusReportToFile(ProtocolBusKind bus,
                                         const BusDecodeResult &res,
                                         qint64 baseEpochNs,
                                         const QString &path,
                                         QString *errOut)
{
    const quint64 nFrames = res.frameCount();
    const quint64 nErrs = res.totalErrorFrameCount();
    if (nFrames == 0) {
        if (errOut) *errOut = QStringLiteral("当前无解码数据可生成诊断报告");
        return false;
    }
    QStringList lines;
    lines << QStringLiteral("====================================================================");
    lines << QStringLiteral("  %1 协议解码诊断报告").arg(BusProtocolDecoders::busDisplayName(bus));
    lines << QStringLiteral("====================================================================");
    lines << QStringLiteral("生成时间：%1").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    lines << QStringLiteral("采样率：%1 Hz").arg(res.sampleRate, 0, 'f', 1);
    lines << QStringLiteral("解码帧数：%1  |  异常帧数：%2").arg(nFrames).arg(nErrs);
    if (!res.summaryNote.isEmpty()) lines << QStringLiteral("摘要：%1").arg(res.summaryNote);
    lines << QString();
    lines << QStringLiteral("--- 前 50 条解码记录 ---");
    const quint64 lim = qMin<quint64>(50ULL, nFrames);
    for (quint64 i = 0; i < lim; ++i) {
        const BusDecodedFrame f = res.frameAt(i);
        lines << QStringLiteral("#%1 [%2] %3 | %4 | %5 | %6 | %7")
            .arg(i + 1ULL)
            .arg(formatTimestampMs(f.startTimeMs, baseEpochNs), f.typeTag, f.idText, f.dataText, f.detailText, f.statusText);
    }
    if (nErrs > 0) {
        lines << QString();
        lines << QStringLiteral("--- 异常记录抽样（最多 100 条） ---");
        int sampled = 0;
        for (quint64 blk = 0; blk < nFrames && sampled < 100; blk += 64ULL) {
            const quint64 blkEnd = qMin<quint64>(nFrames, blk + 64ULL);
            if (res.store && !res.store->anyErrorInRange(blk, blkEnd))
                continue;
            for (quint64 i = blk; i < blkEnd && sampled < 100; ++i) {
                const BusDecodedFrame f = res.frameAt(i);
                if (!f.hasError) continue;
                lines << QStringLiteral("  #%1 [%2] %3 | %4 | %5 | %6")
                    .arg(i + 1ULL)
                    .arg(formatTimestampMs(f.startTimeMs, baseEpochNs), f.typeTag, f.idText, f.dataText, f.statusText);
                ++sampled;
            }
        }
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    QByteArray out("\xEF\xBB\xBF");
    out.append(lines.join(QStringLiteral("\r\n")).toUtf8());
    out.append("\r\n");
    if (file.write(out) != out.size() || !file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    return true;
}

bool ProtocolPanel::exportCsvToFile(const QString &path,
                                    QString *errOut,
                                    const std::atomic_bool *cancel,
                                    const std::function<void(int percent)> &onProgress) const
{
    if (isGenericBusKind(m_activeBus))
        return exportGenericBusCsvToFile(m_model.busResult(), m_baseEpochNs, path, false, nullptr, errOut, cancel, onProgress);
    return exportCsvSnapshotToFile(m_activeBus, m_packetView, m_baseEpochNs,
                                   m_cfg, m_model.result(), m_spiCfg, m_model.spiResult(),
                                   path, CsvExportMode::All, QVector<quint64>(),
                                   errOut, cancel, onProgress);
}

bool ProtocolPanel::exportFilteredCsvToFile(const QString &path,
                                            QString *errOut,
                                            const std::atomic_bool *cancel,
                                            const std::function<void(int percent)> &onProgress) const
{
    if (m_model.isIdentityMode())
        return exportCsvToFile(path, errOut, cancel, onProgress);
    if (isGenericBusKind(m_activeBus)) {
        const auto idx = m_model.visibleIndices();
        return exportGenericBusCsvToFile(m_model.busResult(), m_baseEpochNs, path, false, &idx, errOut, cancel, onProgress);
    }
    return exportCsvSnapshotToFile(m_activeBus, m_packetView, m_baseEpochNs,
                                   m_cfg, m_model.result(), m_spiCfg, m_model.spiResult(),
                                   path, CsvExportMode::FilteredIndices, m_model.visibleIndices(),
                                   errOut, cancel, onProgress);
}

bool ProtocolPanel::exportErrorsCsvToFile(const QString &path,
                                          QString *errOut,
                                          const std::atomic_bool *cancel,
                                          const std::function<void(int percent)> &onProgress) const
{
    if (isGenericBusKind(m_activeBus))
        return exportGenericBusCsvToFile(m_model.busResult(), m_baseEpochNs, path, true, nullptr, errOut, cancel, onProgress);
    return exportCsvSnapshotToFile(m_activeBus, m_packetView, m_baseEpochNs,
                                   m_cfg, m_model.result(), m_spiCfg, m_model.spiResult(),
                                   path, CsvExportMode::ErrorsOnly, QVector<quint64>(),
                                   errOut, cancel, onProgress);
}

bool ProtocolPanel::exportReportToFile(const QString &path, QString *errOut) const
{
    if (isGenericBusKind(m_activeBus))
        return exportGenericBusReportToFile(m_activeBus, m_model.busResult(), m_baseEpochNs, path, errOut);
    return exportReportSnapshotToFile(m_activeBus, m_baseEpochNs,
                                      m_cfg, m_model.result(), m_spiCfg, m_model.spiResult(),
                                      path, errOut);
}

void ProtocolPanel::exportCsv()
{
    const bool isSpi = (m_activeBus == ProtocolBusKind::Spi);
    if (!hasExportableData()) return;

    const QString path = QFileDialog::getSaveFileName(
        this,
        isSpi ? QStringLiteral("导出全部 SPI 协议解码日志") : QStringLiteral("导出全部串口协议解码日志"),
        isSpi ? QStringLiteral("spi_decode.csv") : QStringLiteral("serial_decode.csv"),
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;

    const quint64 totalRows = m_model.totalSourceCount();
    if (totalRows <= kAsyncExportThreshold) {
        QString err;
        if (!exportCsvToFile(path, &err))
            QMessageBox::warning(this, QStringLiteral("导出失败"), err);
        return;
    }

    // 超大结果集：后台线程按不可变快照流式导出（零数据竞争、可取消、绝不卡死 GUI）
    auto cancel = std::make_shared<std::atomic_bool>(false);
    auto *dlg = new QProgressDialog(QStringLiteral("正在流式导出 CSV（共 %1 条）...").arg(totalRows),
                                    QStringLiteral("取消"), 0, 100, this);
    dlg->setWindowModality(Qt::WindowModal);
    dlg->setMinimumDuration(0);
    dlg->setValue(0);
    connect(dlg, &QProgressDialog::canceled, this, [cancel]() {
        cancel->store(true, std::memory_order_relaxed);
    });

    const ProtocolBusKind activeBus = m_activeBus;
    const bool packetView = m_packetView;
    const qint64 baseEpochNs = m_baseEpochNs;
    const SerialDecoderConfig serCfg = m_cfg;
    const SerialDecodeResult serRes = m_model.result();
    const SpiDecoderConfig spiCfg = m_spiCfg;
    const SpiDecodeResult spiRes = m_model.spiResult();
    const BusDecodeResult busRes = m_model.busResult();
    QPointer<ProtocolPanel> self(this);
    QPointer<QProgressDialog> safeDlg(dlg);
    QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                      [self, safeDlg, activeBus, packetView, baseEpochNs,
                       serCfg, serRes, spiCfg, spiRes, busRes, path, cancel]() {
        QString err;
        auto progCb = [safeDlg](int pct) {
            if (!safeDlg) return;
            QMetaObject::invokeMethod(safeDlg, [safeDlg, pct]() {
                if (safeDlg) safeDlg->setValue(pct);
            }, Qt::QueuedConnection);
        };
        const bool ok = isGenericBusKind(activeBus)
            ? exportGenericBusCsvToFile(busRes, baseEpochNs, path, false, nullptr, &err, cancel.get(), progCb)
            : exportCsvSnapshotToFile(
                activeBus, packetView, baseEpochNs, serCfg, serRes, spiCfg, spiRes,
                path, CsvExportMode::All, QVector<quint64>(), &err, cancel.get(), progCb);
        QMetaObject::invokeMethod(self ? static_cast<QObject *>(self) : static_cast<QObject *>(qApp),
                                  [self, safeDlg, ok, err, cancel]() {
            if (safeDlg) {
                safeDlg->close();
                safeDlg->deleteLater();
            }
            if (!ok && !(cancel && cancel->load()) && self)
                QMessageBox::warning(self, QStringLiteral("导出失败"), err);
        }, Qt::QueuedConnection);
    });
}

void ProtocolPanel::exportFilteredCsv()
{
    if (!hasExportableData()) return;
    if (m_model.isIdentityMode()) {
        exportCsv();
        return;
    }
    if (m_model.rowCount() <= 0) {
        QMessageBox::information(this, QStringLiteral("无匹配数据"),
                                 QStringLiteral("当前筛选条件下无匹配行可导出。"));
        return;
    }
    const bool isSpi = (m_activeBus == ProtocolBusKind::Spi);
    const QString path = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("导出当前筛选协议结果"),
        isSpi ? QStringLiteral("spi_filtered.csv") : QStringLiteral("serial_filtered.csv"),
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;

    const QVector<quint64> indices = m_model.visibleIndices();
    if (quint64(indices.size()) <= kAsyncExportThreshold) {
        QString err;
        if (!exportFilteredCsvToFile(path, &err))
            QMessageBox::warning(this, QStringLiteral("导出失败"), err);
        return;
    }

    auto cancel = std::make_shared<std::atomic_bool>(false);
    auto *dlg = new QProgressDialog(QStringLiteral("正在导出筛选结果 CSV（共 %1 条）...").arg(indices.size()),
                                    QStringLiteral("取消"), 0, 100, this);
    dlg->setWindowModality(Qt::WindowModal);
    dlg->setMinimumDuration(0);
    dlg->setValue(0);
    connect(dlg, &QProgressDialog::canceled, this, [cancel]() {
        cancel->store(true, std::memory_order_relaxed);
    });

    const ProtocolBusKind activeBus = m_activeBus;
    const bool packetView = m_packetView;
    const qint64 baseEpochNs = m_baseEpochNs;
    const SerialDecoderConfig serCfg = m_cfg;
    const SerialDecodeResult serRes = m_model.result();
    const SpiDecoderConfig spiCfg = m_spiCfg;
    const SpiDecodeResult spiRes = m_model.spiResult();
    const BusDecodeResult busRes = m_model.busResult();
    QPointer<ProtocolPanel> self(this);
    QPointer<QProgressDialog> safeDlg(dlg);
    QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                      [self, safeDlg, activeBus, packetView, baseEpochNs,
                       serCfg, serRes, spiCfg, spiRes, busRes, path, indices, cancel]() {
        QString err;
        auto progCb = [safeDlg](int pct) {
            if (!safeDlg) return;
            QMetaObject::invokeMethod(safeDlg, [safeDlg, pct]() {
                if (safeDlg) safeDlg->setValue(pct);
            }, Qt::QueuedConnection);
        };
        const bool ok = isGenericBusKind(activeBus)
            ? exportGenericBusCsvToFile(busRes, baseEpochNs, path, false, &indices, &err, cancel.get(), progCb)
            : exportCsvSnapshotToFile(
                activeBus, packetView, baseEpochNs, serCfg, serRes, spiCfg, spiRes,
                path, CsvExportMode::FilteredIndices, indices, &err, cancel.get(), progCb);
        QMetaObject::invokeMethod(self ? static_cast<QObject *>(self) : static_cast<QObject *>(qApp),
                                  [self, safeDlg, ok, err, cancel]() {
            if (safeDlg) {
                safeDlg->close();
                safeDlg->deleteLater();
            }
            if (!ok && !(cancel && cancel->load()) && self)
                QMessageBox::warning(self, QStringLiteral("导出失败"), err);
        }, Qt::QueuedConnection);
    });
}

void ProtocolPanel::exportErrorsCsv()
{
    if (!hasExportableData()) return;
    const bool isSpi = (m_activeBus == ProtocolBusKind::Spi);
    const quint64 errCnt = isGenericBusKind(m_activeBus)
        ? m_model.busResult().totalErrorFrameCount()
        : (isSpi ? m_model.spiResult().totalErrorWordCount()
                 : m_model.result().totalErrorFrameCount());
    if (errCnt == 0) {
        QMessageBox::information(this, QStringLiteral("无异常记录"),
                                 QStringLiteral("当前解码结果中没有异常记录。"));
        return;
    }

    const QString path = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("仅导出协议错误记录"),
        isSpi ? QStringLiteral("spi_errors.csv") : QStringLiteral("serial_errors.csv"),
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;

    const quint64 totalRows = m_model.totalSourceCount();
    if (totalRows <= kAsyncExportThreshold) {
        QString err;
        if (!exportErrorsCsvToFile(path, &err))
            QMessageBox::warning(this, QStringLiteral("导出失败"), err);
        return;
    }

    auto cancel = std::make_shared<std::atomic_bool>(false);
    auto *dlg = new QProgressDialog(QStringLiteral("正在提取并导出异常记录 CSV（共 %1 条异常）...").arg(errCnt),
                                    QStringLiteral("取消"), 0, 100, this);
    dlg->setWindowModality(Qt::WindowModal);
    dlg->setMinimumDuration(0);
    dlg->setValue(0);
    connect(dlg, &QProgressDialog::canceled, this, [cancel]() {
        cancel->store(true, std::memory_order_relaxed);
    });

    const ProtocolBusKind activeBus = m_activeBus;
    const bool packetView = m_packetView;
    const qint64 baseEpochNs = m_baseEpochNs;
    const SerialDecoderConfig serCfg = m_cfg;
    const SerialDecodeResult serRes = m_model.result();
    const SpiDecoderConfig spiCfg = m_spiCfg;
    const SpiDecodeResult spiRes = m_model.spiResult();
    const BusDecodeResult busRes = m_model.busResult();
    QPointer<ProtocolPanel> self(this);
    QPointer<QProgressDialog> safeDlg(dlg);
    QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                      [self, safeDlg, activeBus, packetView, baseEpochNs,
                       serCfg, serRes, spiCfg, spiRes, busRes, path, cancel]() {
        QString err;
        auto progCb = [safeDlg](int pct) {
            if (!safeDlg) return;
            QMetaObject::invokeMethod(safeDlg, [safeDlg, pct]() {
                if (safeDlg) safeDlg->setValue(pct);
            }, Qt::QueuedConnection);
        };
        const bool ok = isGenericBusKind(activeBus)
            ? exportGenericBusCsvToFile(busRes, baseEpochNs, path, true, nullptr, &err, cancel.get(), progCb)
            : exportCsvSnapshotToFile(
                activeBus, packetView, baseEpochNs, serCfg, serRes, spiCfg, spiRes,
                path, CsvExportMode::ErrorsOnly, QVector<quint64>(), &err, cancel.get(), progCb);
        QMetaObject::invokeMethod(self ? static_cast<QObject *>(self) : static_cast<QObject *>(qApp),
                                  [self, safeDlg, ok, err, cancel]() {
            if (safeDlg) {
                safeDlg->close();
                safeDlg->deleteLater();
            }
            if (!ok && !(cancel && cancel->load()) && self)
                QMessageBox::warning(self, QStringLiteral("导出失败"), err);
        }, Qt::QueuedConnection);
    });
}

void ProtocolPanel::exportReportTxt()
{
    if (!hasExportableData()) return;
    const bool isSpi = (m_activeBus == ProtocolBusKind::Spi);
    const QString path = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("导出协议诊断报告"),
        isSpi ? QStringLiteral("spi_report.txt") : QStringLiteral("serial_report.txt"),
        QStringLiteral("文本报告 (*.txt)"));
    if (path.isEmpty()) return;

    QString err;
    if (!exportReportToFile(path, &err))
        QMessageBox::warning(this, QStringLiteral("导出失败"), err);
}
