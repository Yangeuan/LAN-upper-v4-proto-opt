#include "smb_record_reader.h"
#include "protocol_panel.h"

#include <QBrush>
#include <QButtonGroup>
#include <QFileDialog>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QMessageBox>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QStringList>
#include <QTextStream>
#include <QVBoxLayout>
#include <algorithm>

namespace {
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

QString csvEscape(const QString &text)
{
    QString out = text;
    out.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return out;
}
} // namespace

// ============================================================================
// ProtocolTableModel（虚拟化模型：百万行零预分配 QTableWidgetItem）
// ============================================================================

ProtocolTableModel::ProtocolTableModel(QObject *parent)
    : QAbstractTableModel(parent)
{
}

void ProtocolTableModel::setDataAndFilter(const SerialDecoderConfig &cfg,
                                          const SerialDecodeResult &result,
                                          bool packetView,
                                          int busFilter,
                                          bool errorsOnly,
                                          const QString &filterText)
{
    beginResetModel();
    m_busKind = ProtocolBusKind::Serial;
    m_cfg = cfg;
    m_result = result;
    m_packetView = packetView;
    m_busFilter = busFilter;
    m_errorsOnly = errorsOnly;
    m_visibleIndices.clear();

    const QString filter = filterText.trimmed();
    auto matchBus = [busFilter](int busId) -> bool {
        if (busFilter == 1) return busId == 0;
        if (busFilter == 2) return busId == 1;
        return true;
    };

    if (m_packetView) {
        m_visibleIndices.reserve(m_result.packets.size());
        for (int i = 0; i < m_result.packets.size(); ++i) {
            const auto &p = m_result.packets.at(i);
            if (!matchBus(p.busId)) continue;
            if (errorsOnly && p.errorCount == 0) continue;
            if (!filter.isEmpty() &&
                !p.hexText.contains(filter, Qt::CaseInsensitive) &&
                !p.asciiText.contains(filter, Qt::CaseInsensitive))
                continue;
            m_visibleIndices.append(i);
        }
    } else {
        m_visibleIndices.reserve(m_result.frames.size());
        for (int i = 0; i < m_result.frames.size(); ++i) {
            const auto &f = m_result.frames.at(i);
            if (!matchBus(f.busId)) continue;
            if (errorsOnly && !f.hasError()) continue;
            if (!filter.isEmpty()) {
                const QString hexStr = f.formatValue(SerialDisplayRadix::Hex, m_cfg.dataBits);
                const QString ascStr = f.asciiChar();
                if (!hexStr.contains(filter, Qt::CaseInsensitive) &&
                    !ascStr.contains(filter, Qt::CaseInsensitive))
                    continue;
            }
            m_visibleIndices.append(i);
        }
    }
    endResetModel();
}

void ProtocolTableModel::setSpiDataAndFilter(const SpiDecoderConfig &cfg,
                                             const SpiDecodeResult &result,
                                             bool packetView,
                                             bool errorsOnly,
                                             const QString &filterText)
{
    beginResetModel();
    m_busKind = ProtocolBusKind::Spi;
    m_spiCfg = cfg;
    m_spiResult = result;
    m_packetView = packetView;
    m_errorsOnly = errorsOnly;
    m_visibleIndices.clear();

    const QString filter = filterText.trimmed();
    const bool checkRadix = (m_spiCfg.radix != SerialDisplayRadix::Hex);

    if (m_packetView) {
        m_visibleIndices.reserve(m_spiResult.transactions.size());
        for (int i = 0; i < m_spiResult.transactions.size(); ++i) {
            const auto &tx = m_spiResult.transactions.at(i);
            if (errorsOnly && !tx.hasError()) continue;
            if (!filter.isEmpty()) {
                bool hit = (m_spiCfg.hasMosi() && tx.mosiHexText.contains(filter, Qt::CaseInsensitive)) ||
                           (m_spiCfg.hasMiso() && tx.misoHexText.contains(filter, Qt::CaseInsensitive)) ||
                           (m_spiCfg.hasMosi() && tx.mosiAsciiText.contains(filter, Qt::CaseInsensitive)) ||
                           (m_spiCfg.hasMiso() && tx.misoAsciiText.contains(filter, Qt::CaseInsensitive)) ||
                           tx.statusText.contains(filter, Qt::CaseInsensitive);
                if (!hit && checkRadix) {
                    const int first = qMax(0, tx.firstWordIdx);
                    const int end = qMin(m_spiResult.words.size(), first + tx.wordCount);
                    for (int wIdx = first; wIdx < end; ++wIdx) {
                        const auto &w = m_spiResult.words.at(wIdx);
                        if ((w.hasMosi && w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                            (w.hasMiso && w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits).contains(filter, Qt::CaseInsensitive))) {
                            hit = true;
                            break;
                        }
                    }
                }
                if (!hit) continue;
            }
            m_visibleIndices.append(i);
        }
    } else {
        m_visibleIndices.reserve(m_spiResult.words.size());
        for (int i = 0; i < m_spiResult.words.size(); ++i) {
            const auto &w = m_spiResult.words.at(i);
            if (errorsOnly && !w.hasError()) continue;
            if (!filter.isEmpty()) {
                const bool hit =
                    (w.hasMosi && w.formatMosi(SerialDisplayRadix::Hex, m_spiCfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                    (w.hasMiso && w.formatMiso(SerialDisplayRadix::Hex, m_spiCfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                    (checkRadix && w.hasMosi && w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                    (checkRadix && w.hasMiso && w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits).contains(filter, Qt::CaseInsensitive)) ||
                    w.asciiPairText(m_spiCfg.wordBits).contains(filter, Qt::CaseInsensitive) ||
                    w.statusText().contains(filter, Qt::CaseInsensitive);
                if (!hit) continue;
            }
            m_visibleIndices.append(i);
        }
    }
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
    return parent.isValid() ? 0 : m_visibleIndices.size();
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

QString ProtocolTableModel::formatSpiTxData(const SpiDecodedTransaction &tx, bool isMosi) const
{
    if ((isMosi && !m_spiCfg.hasMosi()) || (!isMosi && !m_spiCfg.hasMiso()))
        return QStringLiteral("-");
    if (m_spiCfg.radix == SerialDisplayRadix::Hex)
        return isMosi ? tx.mosiHexText : tx.misoHexText;

    const int first = qMax(0, tx.firstWordIdx);
    const int limit = qMin(tx.wordCount, 64);
    const int end = qMin(m_spiResult.words.size(), first + limit);
    QStringList parts;
    parts.reserve(qMax(0, end - first));
    for (int i = first; i < end; ++i) {
        const auto &w = m_spiResult.words.at(i);
        parts.append(isMosi ? w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits)
                            : w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits));
    }
    QString joined = parts.join(QLatin1Char(' '));
    if (tx.wordCount > 64)
        joined += QStringLiteral(" ...");
    return joined;
}

QString ProtocolTableModel::formatSpiTxAscii(const SpiDecodedTransaction &tx) const
{
    if (m_spiCfg.hasMosi() && m_spiCfg.hasMiso())
        return QStringLiteral("%1 | %2").arg(tx.mosiAsciiText, tx.misoAsciiText);
    if (m_spiCfg.hasMosi())
        return tx.mosiAsciiText;
    if (m_spiCfg.hasMiso())
        return tx.misoAsciiText;
    return QString();
}

QString ProtocolTableModel::spiCellText(int row, int col) const
{
    const int idx = m_visibleIndices.at(row);
    if (m_packetView) {
        const auto &tx = m_spiResult.transactions.at(idx);
        switch (col) {
        case 0: return QString::number(idx + 1);
        case 1: return formatTimestampMs(tx.startTimeMs, m_baseEpochNs);
        case 2: return QString::number(tx.wordCount);
        case 3: return formatSpiTxData(tx, true);
        case 4: return formatSpiTxData(tx, false);
        case 5: return formatSpiTxAscii(tx);
        case 6: return tx.statusText;
        default: return QString();
        }
    }
    const auto &w = m_spiResult.words.at(idx);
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
    case 0: return QString::number(idx + 1);
    case 1: return formatTimestampMs(w.startTimeMs, m_baseEpochNs);
    case 2: return QString::number(w.transactionId + 1);
    case 3: return fmtWordSide(w.hasMosi, w.hasMosi ? w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits) : QString());
    case 4: return fmtWordSide(w.hasMiso, w.hasMiso ? w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits) : QString());
    case 5: return w.asciiPairText(m_spiCfg.wordBits);
    case 6: return w.statusText();
    default: return QString();
    }
}

QString ProtocolTableModel::cellText(int row, int col) const
{
    if (m_busKind == ProtocolBusKind::Spi)
        return spiCellText(row, col);
    const int idx = m_visibleIndices.at(row);
    if (m_packetView) {
        const auto &p = m_result.packets.at(idx);
        switch (col) {
        case 0: return QString::number(idx + 1);
        case 1: return formatTimestampMs(p.startTimeMs, m_baseEpochNs);
        case 2:
            if (m_cfg.protocol == SerialProtocol::Rs422)
                return (p.busId == 1) ? QStringLiteral("RX") : QStringLiteral("TX");
            return (m_cfg.protocol == SerialProtocol::Rs485) ? QStringLiteral("485") : QStringLiteral("BUS");
        case 3: return QString::number(p.frameCount);
        case 4: return p.hexText;
        case 5: return p.asciiText;
        case 6: return p.statusText;
        default: return QString();
        }
    }
    const auto &f = m_result.frames.at(idx);
    switch (col) {
    case 0: return QString::number(idx + 1);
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
    if (row < 0 || row >= m_visibleIndices.size() || col < 0 || col >= 7)
        return QVariant();

    const int idx = m_visibleIndices.at(row);
    if (role == Qt::DisplayRole)
        return cellText(row, col);

    if (m_busKind == ProtocolBusKind::Spi) {
        if (role == Qt::ToolTipRole && (col >= 3 && col <= 6))
            return spiCellText(row, col);

        if (role == Qt::FontRole) {
            QFont f(QStringLiteral("Consolas"));
            f.setPointSize(9);
            return f;
        }

        if (m_packetView) {
            const auto &tx = m_spiResult.transactions.at(idx);
            if (role == Qt::TextAlignmentRole) {
                if (col == 0 || col == 2)
                    return int(Qt::AlignCenter);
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

        const auto &w = m_spiResult.words.at(idx);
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

    if (role == Qt::FontRole) {
        QFont f(QStringLiteral("Consolas"));
        f.setPointSize(9);
        return f;
    }

    if (m_packetView) {
        const auto &p = m_result.packets.at(idx);
        if (role == Qt::TextAlignmentRole) {
            if (col == 0 || col == 2 || col == 3)
                return int(Qt::AlignCenter);
            return int(Qt::AlignVCenter | Qt::AlignLeft);
        }
        if (role == Qt::BackgroundRole && p.errorCount > 0)
            return QBrush(QColor(0x3D, 0x15, 0x1B));
        if (role == Qt::ForegroundRole) {
            if (col == 2)
                return QBrush(p.busId == 1 ? QColor(QStringLiteral("#6EDBA8"))
                                           : QColor(QStringLiteral("#79D0EE")));
            if (col == 6)
                return QBrush(p.errorCount > 0 ? QColor(QStringLiteral("#FF8A8A"))
                                               : QColor(QStringLiteral("#8598AE")));
        }
        return QVariant();
    }

    const auto &f = m_result.frames.at(idx);
    if (role == Qt::TextAlignmentRole) {
        return (col != 1) ? int(Qt::AlignCenter) : int(Qt::AlignVCenter | Qt::AlignLeft);
    }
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

int ProtocolTableModel::sourceIndexAtRow(int row) const
{
    if (row < 0 || row >= m_visibleIndices.size()) return -1;
    return m_visibleIndices.at(row);
}

int ProtocolTableModel::findRowForFrame(int frameIndex) const
{
    if (m_busKind != ProtocolBusKind::Serial ||
        frameIndex < 0 || frameIndex >= m_result.frames.size() || m_visibleIndices.isEmpty())
        return -1;

    if (!m_packetView) {
        auto it = std::lower_bound(m_visibleIndices.cbegin(), m_visibleIndices.cend(), frameIndex);
        if (it != m_visibleIndices.cend() && *it == frameIndex)
            return int(it - m_visibleIndices.cbegin());
        return -1;
    }

    const auto &fr = m_result.frames.at(frameIndex);
    const auto &pkts = m_result.packets;
    auto it = std::upper_bound(
        m_visibleIndices.cbegin(), m_visibleIndices.cend(), fr.startTimeMs,
        [&pkts](double targetStartMs, int pIdx) {
            return targetStartMs < pkts.at(pIdx).startTimeMs;
        });

    const int hiRow = qMin(m_visibleIndices.size() - 1, int(it - m_visibleIndices.cbegin()));
    for (int r = hiRow; r >= 0; --r) {
        const auto &p = pkts.at(m_visibleIndices.at(r));
        if (p.busId == fr.busId &&
            frameIndex >= p.firstFrameIdx &&
            fr.startTimeMs >= p.startTimeMs - 1e-6 &&
            fr.endTimeMs <= p.endTimeMs + 1e-6) {
            return r;
        }
        if (p.endTimeMs + 1e-6 < fr.startTimeMs && r < hiRow - 4)
            break;
    }

    // 兜底：若双工时间戳交叉导致边界容差未命中，再向上局部比对所属区间
    for (int r = hiRow; r >= 0 && r >= hiRow - 16; --r) {
        const auto &p = pkts.at(m_visibleIndices.at(r));
        if (frameIndex >= p.firstFrameIdx && frameIndex < p.firstFrameIdx + p.frameCount)
            return r;
    }
    return -1;
}

int ProtocolTableModel::findRowForSpiWord(int wordIndex) const
{
    if (m_busKind != ProtocolBusKind::Spi ||
        wordIndex < 0 || wordIndex >= m_spiResult.words.size() || m_visibleIndices.isEmpty())
        return -1;

    if (!m_packetView) {
        auto it = std::lower_bound(m_visibleIndices.cbegin(), m_visibleIndices.cend(), wordIndex);
        if (it != m_visibleIndices.cend() && *it == wordIndex)
            return int(it - m_visibleIndices.cbegin());
        return -1;
    }

    const auto &txs = m_spiResult.transactions;
    auto it = std::upper_bound(
        m_visibleIndices.cbegin(), m_visibleIndices.cend(), wordIndex,
        [&txs](int targetWordIdx, int txIdx) {
            return targetWordIdx < txs.at(txIdx).firstWordIdx;
        });

    const int hiRow = qMin(m_visibleIndices.size() - 1, int(it - m_visibleIndices.cbegin()));
    for (int r = hiRow; r >= 0; --r) {
        const auto &tx = txs.at(m_visibleIndices.at(r));
        if (wordIndex >= tx.firstWordIdx && wordIndex < tx.firstWordIdx + tx.wordCount)
            return r;
        if (tx.firstWordIdx + tx.wordCount <= wordIndex && r < hiRow - 4)
            break;
    }
    return -1;
}

bool ProtocolTableModel::rowMatchesFilter(int row, const QString &needle) const
{
    if (row < 0 || row >= m_visibleIndices.size()) return false;
    if (needle.isEmpty()) return true;
    const int idx = m_visibleIndices.at(row);
    if (m_busKind == ProtocolBusKind::Spi) {
        if (m_packetView) {
            const auto &tx = m_spiResult.transactions.at(idx);
            if ((m_spiCfg.hasMosi() && tx.mosiHexText.contains(needle, Qt::CaseInsensitive)) ||
                (m_spiCfg.hasMiso() && tx.misoHexText.contains(needle, Qt::CaseInsensitive)) ||
                (m_spiCfg.hasMosi() && tx.mosiAsciiText.contains(needle, Qt::CaseInsensitive)) ||
                (m_spiCfg.hasMiso() && tx.misoAsciiText.contains(needle, Qt::CaseInsensitive)) ||
                tx.statusText.contains(needle, Qt::CaseInsensitive)) {
                return true;
            }
            if (m_spiCfg.radix != SerialDisplayRadix::Hex) {
                const int first = qMax(0, tx.firstWordIdx);
                const int end = qMin(m_spiResult.words.size(), first + tx.wordCount);
                for (int wIdx = first; wIdx < end; ++wIdx) {
                    const auto &w = m_spiResult.words.at(wIdx);
                    if ((w.hasMosi && w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits).contains(needle, Qt::CaseInsensitive)) ||
                        (w.hasMiso && w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits).contains(needle, Qt::CaseInsensitive)))
                        return true;
                }
            }
            return false;
        }
        const auto &w = m_spiResult.words.at(idx);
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
        const auto &p = m_result.packets.at(idx);
        return p.hexText.contains(needle, Qt::CaseInsensitive) ||
               p.asciiText.contains(needle, Qt::CaseInsensitive);
    }
    const auto &f = m_result.frames.at(idx);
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

    m_searchEdit = new QLineEdit(bar);
    m_searchEdit->setObjectName(QStringLiteral("protocolSearchEdit"));
    m_searchEdit->setPlaceholderText(QStringLiteral("搜索 HEX / ASCII"));
    m_searchEdit->setMinimumWidth(68);
    m_searchEdit->setMaximumWidth(148);
    m_searchEdit->setStyleSheet(QStringLiteral(
        "QLineEdit { background:#0D131D; color:#DCE7F3; border:1px solid #35475E;"
        " border-radius:2px; padding:1px 5px; font-size:11px; min-height:18px; }"
        "QLineEdit:focus { border-color:#39A5C8; }"));
    connect(m_searchEdit, &QLineEdit::textChanged, this, &ProtocolPanel::rebuildTable);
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

    m_exportBtn = new QPushButton(QStringLiteral("导出 CSV..."), bar);
    m_exportBtn->setObjectName(QStringLiteral("protocolExportBtn"));
    m_exportBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:1px 8px; font-size:11px; min-height:18px; }"
        "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; }"));
    connect(m_exportBtn, &QPushButton::clicked, this, &ProtocolPanel::exportCsv);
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

void ProtocolPanel::setPacketView(bool packetView)
{
    m_packetView = packetView;
    if (m_viewModeBtns[packetView ? 0 : 1])
        m_viewModeBtns[packetView ? 0 : 1]->setChecked(true);
    rebuildTable();
}

void ProtocolPanel::setActiveBusMode(ProtocolBusKind bus)
{
    m_activeBus = bus;
    updateToolbarForBus();
    if (bus == ProtocolBusKind::Spi) {
        if (m_exportBtn) m_exportBtn->setEnabled(!m_model.spiResult().words.isEmpty());
        if (m_summaryLabel && !m_spiCfg.enabled && m_model.spiResult().words.isEmpty()) {
            m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
            m_summaryLabel->setText(QStringLiteral("未启用 SPI 解码"));
        }
    } else {
        if (m_exportBtn) m_exportBtn->setEnabled(!m_model.result().frames.isEmpty());
        if (m_summaryLabel && !m_cfg.enabled && m_model.result().frames.isEmpty()) {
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

void ProtocolPanel::updateToolbarForBus()
{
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
    m_activeBus = ProtocolBusKind::Serial;
    m_cfg = cfg;
    updateToolbarForBus();
    const bool dual = cfg.hasRxBus();
    m_busFilterWrap->setVisible(dual);
    if (!dual) {
        m_busFilter = 0;
        m_busFilterBtns[0]->setChecked(true);
    }

    const int errCnt = result.totalErrorFrames();
    if (!cfg.enabled) {
        m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
        m_summaryLabel->setText(QStringLiteral("未启用协议解码"));
    } else if (result.overviewTooCoarse) {
        m_summaryLabel->setStyleSheet(QStringLiteral("color:#E8B66D; font-size:11px;"));
        m_summaryLabel->setText(QStringLiteral("当前视窗处于降采样概览态，请放大视窗或点击“全记录后台解码”"));
    } else {
        QString txt = QStringLiteral("%1 包 · %2 字节 · %3 错")
            .arg(result.packets.size()).arg(result.frames.size()).arg(errCnt);
        if (result.samplesPerBit > 0.0)
            txt += QStringLiteral(" · %1 点/bit").arg(result.samplesPerBit, 0, 'f', 1);
        if (!result.summaryNote.isEmpty())
            txt += QStringLiteral(" · %1").arg(result.summaryNote);
        const char *col = errCnt > 0 ? "#E07A84"
            : (result.samplesPerBit > 0.0 && result.samplesPerBit < 4.0) ? "#E8B66D" : "#65C69F";
        m_summaryLabel->setStyleSheet(QStringLiteral("color:%1; font-size:11px;").arg(QLatin1String(col)));
        m_summaryLabel->setText(txt);
    }
    m_exportBtn->setEnabled(!result.frames.isEmpty());

    m_syncing = true;
    m_model.setDataAndFilter(m_cfg, result, m_packetView, m_busFilter,
                             m_errorsOnlyCheck->isChecked(), m_searchEdit->text());
    applyColumnSizing();
    m_syncing = false;
}

void ProtocolPanel::setSpiDecodeResult(const SpiDecoderConfig &cfg, const SpiDecodeResult &result)
{
    m_activeBus = ProtocolBusKind::Spi;
    m_spiCfg = cfg;
    updateToolbarForBus();

    const int errCnt = result.totalErrorWords();
    if (!cfg.enabled) {
        m_summaryLabel->setStyleSheet(QStringLiteral("color:#8598AE; font-size:11px;"));
        m_summaryLabel->setText(QStringLiteral("未启用 SPI 解码"));
    } else if (result.overviewTooCoarse) {
        m_summaryLabel->setStyleSheet(QStringLiteral("color:#E8B66D; font-size:11px;"));
        m_summaryLabel->setText(result.summaryNote.isEmpty()
            ? QStringLiteral("当前视窗处于降采样概览态，请放大视窗或点击“全记录后台解码”")
            : result.summaryNote);
    } else {
        QString txt = QStringLiteral("共 %1 笔事务 / %2 字 · 异常 %3")
            .arg(result.transactions.size()).arg(result.words.size()).arg(errCnt);
        if (result.samplesPerSclk > 0.0)
            txt += QStringLiteral(" · %1 点/clk").arg(result.samplesPerSclk, 0, 'f', 1);
        if (!result.summaryNote.isEmpty())
            txt += QStringLiteral(" · %1").arg(result.summaryNote);
        const char *col = errCnt > 0 ? "#E07A84"
            : (result.samplesPerSclk > 0.0 && result.samplesPerSclk < 4.0) ? "#E8B66D" : "#65C69F";
        m_summaryLabel->setStyleSheet(QStringLiteral("color:%1; font-size:11px;").arg(QLatin1String(col)));
        m_summaryLabel->setText(txt);
    }
    m_exportBtn->setEnabled(!result.words.isEmpty());

    m_syncing = true;
    m_model.setSpiDataAndFilter(m_spiCfg, result, m_packetView,
                                m_errorsOnlyCheck->isChecked(), m_searchEdit->text());
    applyColumnSizing();
    m_syncing = false;
}

void ProtocolPanel::rebuildTable()
{
    m_syncing = true;
    if (m_activeBus == ProtocolBusKind::Spi) {
        m_model.setSpiDataAndFilter(m_spiCfg, m_model.spiResult(), m_packetView,
                                    m_errorsOnlyCheck->isChecked(), m_searchEdit->text());
    } else {
        m_model.setDataAndFilter(m_cfg, m_model.result(), m_packetView, m_busFilter,
                                 m_errorsOnlyCheck->isChecked(), m_searchEdit->text());
    }
    applyColumnSizing();
    m_syncing = false;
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
    const int srcIdx = m_model.sourceIndexAtRow(row);
    if (srcIdx < 0) return;
    if (m_activeBus == ProtocolBusKind::Spi) {
        const auto &res = m_model.spiResult();
        if (m_packetView) {
            if (srcIdx < res.transactions.size()) {
                const auto &tx = res.transactions.at(srcIdx);
                emit jumpToTimeRangeRequested(tx.startTimeMs, tx.endTimeMs, tx.firstWordIdx);
            }
        } else {
            if (srcIdx < res.words.size()) {
                const auto &w = res.words.at(srcIdx);
                emit jumpToTimeRangeRequested(w.startTimeMs, w.endTimeMs, srcIdx);
            }
        }
        return;
    }
    const auto &res = m_model.result();
    if (m_packetView) {
        if (srcIdx < res.packets.size()) {
            const auto &pkt = res.packets.at(srcIdx);
            emit jumpToTimeRangeRequested(pkt.startTimeMs, pkt.endTimeMs, pkt.firstFrameIdx);
        }
    } else {
        if (srcIdx < res.frames.size()) {
            const auto &fr = res.frames.at(srcIdx);
            emit jumpToTimeRangeRequested(fr.startTimeMs, fr.endTimeMs, srcIdx);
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

bool ProtocolPanel::exportCsvToFile(const QString &path, QString *errOut) const
{
    const auto utcColumn = [this](double ms) {
        return m_baseEpochNs < 0 ? QString() : QStringLiteral(",%1,%2").arg(ms, 0, 'f', 9)
            .arg(formatUtcEpochNsIso(m_baseEpochNs + std::llround(ms * 1e6)));
    };
    const QString utcHeader = m_baseEpochNs < 0 ? QString() : QStringLiteral(",StartTime_ms,Start_UTC_ISO");
    if (path.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("输出路径为空");
        return false;
    }
    if (m_activeBus == ProtocolBusKind::Spi) {
        const auto &res = m_model.spiResult();
        if (res.words.isEmpty()) {
            if (errOut) *errOut = QStringLiteral("无 SPI 解码数据可导出");
            return false;
        }
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
            if (errOut) *errOut = file.errorString();
            return false;
        }
        QTextStream out(&file);
        out.setCodec("UTF-8");
        out.setGenerateByteOrderMark(true);
        if (m_packetView && !res.transactions.isEmpty()) {
            out << QStringLiteral("序号,起始样本,结束样本,起始时间(ms),结束时间(ms),字数,MOSI,MISO,ASCII,状态") << utcHeader << '\n';
            for (int i = 0; i < res.transactions.size(); ++i) {
                const auto &tx = res.transactions.at(i);
                const QString mosiStr = m_spiCfg.hasMosi() ? tx.mosiHexText : QStringLiteral("-");
                const QString misoStr = m_spiCfg.hasMiso() ? tx.misoHexText : QStringLiteral("-");
                QString ascStr;
                if (m_spiCfg.hasMosi() && m_spiCfg.hasMiso())
                    ascStr = QStringLiteral("%1 | %2").arg(tx.mosiAsciiText, tx.misoAsciiText);
                else if (m_spiCfg.hasMosi())
                    ascStr = tx.mosiAsciiText;
                else if (m_spiCfg.hasMiso())
                    ascStr = tx.misoAsciiText;
                out << (i + 1) << ',' << tx.startSample << ',' << tx.endSample << ','
                    << QString::number(tx.startTimeMs, 'f', 9) << ','
                    << QString::number(tx.endTimeMs, 'f', 9) << ','
                    << tx.wordCount << ",\"" << csvEscape(mosiStr) << "\",\""
                    << csvEscape(misoStr) << "\",\"" << csvEscape(ascStr) << "\",\""
                    << csvEscape(tx.statusText) << '"' << utcColumn(tx.startTimeMs) << '\n';
            }
        } else {
            out << QStringLiteral("序号,事务#,起始样本,结束样本,起始时间(ms),结束时间(ms),位宽,MOSI,MISO,ASCII,状态") << utcHeader << '\n';
            for (int i = 0; i < res.words.size(); ++i) {
                const auto &w = res.words.at(i);
                const QString mosiStr = w.hasMosi
                    ? w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits) : QStringLiteral("-");
                const QString misoStr = w.hasMiso
                    ? w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits) : QStringLiteral("-");
                out << (i + 1) << ',' << (w.transactionId + 1) << ','
                    << w.startSample << ',' << w.endSample << ','
                    << QString::number(w.startTimeMs, 'f', 9) << ','
                    << QString::number(w.endTimeMs, 'f', 9) << ','
                    << w.bitCount << ",\"" << csvEscape(mosiStr) << "\",\""
                    << csvEscape(misoStr) << "\",\""
                    << csvEscape(w.asciiPairText(m_spiCfg.wordBits)) << "\",\""
                    << csvEscape(w.statusText()) << '"' << utcColumn(w.startTimeMs) << '\n';
            }
        }
        if (!file.commit()) {
            if (errOut) *errOut = file.errorString();
            return false;
        }
        return true;
    }

    const auto &res = m_model.result();
    if (res.frames.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("无串口解码数据可导出");
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    QTextStream out(&file);
    out.setCodec("UTF-8");
    out.setGenerateByteOrderMark(true);
    if (m_packetView && !res.packets.isEmpty()) {
        out << QStringLiteral("序号,起始时间(ms),结束时间(ms),总线,字节数,HEX报文,ASCII,状态") << utcHeader << '\n';
        for (int i = 0; i < res.packets.size(); ++i) {
            const auto &p = res.packets.at(i);
            const QString busStr = (m_cfg.protocol == SerialProtocol::Rs422)
                ? (p.busId == 1 ? QStringLiteral("RX") : QStringLiteral("TX"))
                : (m_cfg.protocol == SerialProtocol::Rs485 ? QStringLiteral("485") : QStringLiteral("BUS"));
            out << (i + 1) << ',' << QString::number(p.startTimeMs, 'f', 6) << ','
                << QString::number(p.endTimeMs, 'f', 6) << ',' << busStr << ','
                << p.frameCount << ",\"" << p.hexText << "\",\"" << csvEscape(p.asciiText) << "\","
                << p.statusText << utcColumn(p.startTimeMs) << '\n';
        }
    } else {
        out << QStringLiteral("序号,起始时间(ms),结束时间(ms),总线,HEX,DEC,ASCII,状态") << utcHeader << '\n';
        for (int i = 0; i < res.frames.size(); ++i) {
            const auto &f = res.frames.at(i);
            out << (i + 1) << ',' << QString::number(f.startTimeMs, 'f', 6) << ','
                << QString::number(f.endTimeMs, 'f', 6) << ','
                << f.busLabel(m_cfg.protocol) << ','
                << "0x" << f.formatValue(SerialDisplayRadix::Hex, m_cfg.dataBits) << ','
                << f.value << ",\"" << f.asciiChar() << "\"," << f.statusText() << utcColumn(f.startTimeMs) << '\n';
        }
    }
    if (!file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    return true;
}

void ProtocolPanel::exportCsv()
{
    if (m_activeBus == ProtocolBusKind::Spi) {
        if (m_model.spiResult().words.isEmpty()) return;
        const QString path = QFileDialog::getSaveFileName(
            this, QStringLiteral("导出 SPI 协议解码日志"),
            QStringLiteral("spi_decode.csv"), QStringLiteral("CSV 文件 (*.csv)"));
        if (path.isEmpty()) return;
        QString err;
        if (!exportCsvToFile(path, &err))
            QMessageBox::warning(this, QStringLiteral("导出失败"), err);
        return;
    }

    if (m_model.result().frames.isEmpty()) return;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出协议解码日志"),
        QStringLiteral("serial_decode.csv"), QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;
    QString err;
    if (!exportCsvToFile(path, &err))
        QMessageBox::warning(this, QStringLiteral("导出失败"), err);
}
