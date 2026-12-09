#include "record_list_model.h"
#include "frame_def.h"

#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QPainter>
#include <algorithm>
#include <cmath>

namespace {

QString shortRateStr(quint32 hz)
{
    if (hz >= 1000000u) {
        const double m = double(hz) / 1e6;
        return (std::fabs(m - std::round(m)) < 1e-3)
            ? QStringLiteral("%1M").arg(qRound(m))
            : QStringLiteral("%1M").arg(m, 0, 'g', 4);
    }
    if (hz >= 1000u) {
        const double k = double(hz) / 1e3;
        return (std::fabs(k - std::round(k)) < 1e-3)
            ? QStringLiteral("%1K").arg(qRound(k))
            : QStringLiteral("%1K").arg(k, 0, 'g', 4);
    }
    return QStringLiteral("%1Hz").arg(hz);
}

QString shortPointsStr(quint64 pts)
{
    if (pts >= 1000000ULL) return QStringLiteral("%1M点").arg(double(pts) / 1e6, 0, 'g', 3);
    if (pts >= 1000ULL) return QStringLiteral("%1K点").arg(double(pts) / 1e3, 0, 'g', 3);
    return QStringLiteral("%1点").arg(pts);
}

QString shortTrigDesc(const SmbRecordInfo &info)
{
    if (!info.finite) return QString();
    if (!info.channelTrigger) return QStringLiteral("软触");
    const QString ch = (info.triggerChannel >= 0) ? QStringLiteral("CH%1").arg(info.triggerChannel)
                                                  : QStringLiteral("CH?");
    const QString edge = (info.triggerEdge == 1) ? QStringLiteral("↓")
                       : (info.triggerEdge == 2) ? QStringLiteral("↑") : QString();
    const double v = double(info.triggerLevelUv) / 1000000.0;
    return QStringLiteral("%1%2 %3V").arg(ch, edge).arg(v, 0, 'g', 3);
}

QString recordTypeLabel(const SmbRecordInfo &info)
{
    if (info.triggerRun) return QStringLiteral("触发运行");
    return info.finite ? QStringLiteral("单次触发") : QStringLiteral("连续记录");
}

QString dateGroupKey(const SmbRecordInfo &info)
{
    return formatDisplayDateTime(info.startUtc, QStringLiteral("yyyy-MM-dd"));
}

QString friendlyDateTitle(const QString &ymd)
{
    const QDate d = QDate::fromString(ymd, QStringLiteral("yyyy-MM-dd"));
    if (!d.isValid()) return ymd;
    const QDate today = QDate::currentDate();
    if (d == today) return QStringLiteral("今天");
    if (d == today.addDays(-1)) return QStringLiteral("昨天");
    return ymd;
}

bool matchesSearch(const SmbRecordInfo &info, const QString &needle)
{
    if (needle.isEmpty()) return true;
    const QString q = needle.toLower();
    if (QString::number(info.recordId).contains(q)) return true;
    if (QStringLiteral("#%1").arg(info.recordId).contains(q)) return true;
    if (recordTypeLabel(info).toLower().contains(q)) return true;
    if (info.boardModel.toLower().contains(q)) return true;
    if (shortRateStr(info.sampleRate).toLower().contains(q)) return true;
    if (shortTrigDesc(info).toLower().contains(q)) return true;
    if (formatDisplayDateTime(info.startUtc, QStringLiteral("yyyy-MM-dd HH:mm:ss")).toLower().contains(q))
        return true;
    if (RecordListModel::isAnomalyRecord(info) &&
        (q.contains(QStringLiteral("异常")) || q.contains(QStringLiteral("丢点")) || q.contains(QStringLiteral("偏低"))))
        return true;
    for (int ch = 0; ch < 32; ++ch) {
        if ((info.channelMask & (1u << ch)) && !info.channelNames[size_t(ch)].isEmpty()
            && info.channelNames[size_t(ch)].toLower().contains(q))
            return true;
    }
    return false;
}

} // namespace

RecordListModel::RecordListModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

bool RecordListModel::isAnomalyRecord(const SmbRecordInfo &info)
{
    return !info.finalized ||
           info.endStatus != FRAME_STATUS_OK ||
           info.fifoOverflows > 0 ||
           info.hasEffectiveRateShortfall();
}

void RecordListModel::setRecords(const QVector<SmbRecordInfo> &records)
{
    m_records = records;
    rebuildRows();
}

void RecordListModel::setFilterType(FilterType type)
{
    if (m_filterType == type) return;
    m_filterType = type;
    rebuildRows();
}

void RecordListModel::setSearchText(const QString &text)
{
    const QString trimmed = text.trimmed();
    if (m_searchText == trimmed) return;
    m_searchText = trimmed;
    rebuildRows();
}

void RecordListModel::setSortOrder(SortOrder order)
{
    if (m_sortOrder == order) return;
    m_sortOrder = order;
    rebuildRows();
}

void RecordListModel::setLoadedScreens(const QHash<QString, int> &dirToScreenNumber)
{
    if (m_loadedScreens == dirToScreenNumber) return;
    m_loadedScreens = dirToScreenNumber;
    if (!m_rows.isEmpty())
        emit dataChanged(index(0, 0), index(m_rows.size() - 1, 0), {LoadedScreenRole});
}

void RecordListModel::setRoundCountOverride(const QString &directory, int roundCount)
{
    if (m_roundCountOverrides.value(directory, -1) == roundCount) return;
    m_roundCountOverrides.insert(directory, roundCount);
    const QModelIndex idx = indexForRecordDirectory(directory);
    if (idx.isValid())
        emit dataChanged(idx, idx, {RoundCountOverrideRole});
}

void RecordListModel::updateRecordChannelNames(const QString &directory, const std::array<QString, 32> &names)
{
    bool changed = false;
    for (auto &rec : m_records) {
        if (rec.directory == directory) {
            rec.channelNames = names;
            changed = true;
        }
    }
    if (!changed) return;
    if (!m_searchText.isEmpty()) {
        rebuildRows();
        return;
    }
    const QModelIndex idx = indexForRecordDirectory(directory);
    if (idx.isValid())
        emit dataChanged(idx, idx);
}

void RecordListModel::refreshDisplayTimeZone()
{
    rebuildRows();
}

int RecordListModel::filterBadgeCount(FilterType type) const
{
    const int i = int(type);
    return (i >= 0 && i < FilterCount) ? m_filterCounts[i] : 0;
}

void RecordListModel::rebuildRows()
{
    beginResetModel();
    m_rows.clear();
    m_visibleRecordCount = 0;
    for (int i = 0; i < FilterCount; ++i) m_filterCounts[i] = 0;

    // 1. 先按搜索词过滤并统计各类型角标数量
    QVector<int> matched;
    matched.reserve(m_records.size());
    for (int i = 0; i < m_records.size(); ++i) {
        const auto &info = m_records.at(i);
        if (!matchesSearch(info, m_searchText)) continue;
        ++m_filterCounts[FilterAll];
        if (info.triggerRun) ++m_filterCounts[FilterTriggerRun];
        else if (info.finite) ++m_filterCounts[FilterSingleShot];
        else ++m_filterCounts[FilterContinuous];
        if (isAnomalyRecord(info)) ++m_filterCounts[FilterAnomaly];

        bool keep = true;
        switch (m_filterType) {
        case FilterTriggerRun: keep = info.triggerRun; break;
        case FilterSingleShot: keep = info.finite && !info.triggerRun; break;
        case FilterContinuous: keep = !info.finite; break;
        case FilterAnomaly:    keep = isAnomalyRecord(info); break;
        case FilterAll:
        default: break;
        }
        if (keep) matched.append(i);
    }

    // 2. 排序
    std::stable_sort(matched.begin(), matched.end(), [this](int ia, int ib) {
        const auto &a = m_records.at(ia);
        const auto &b = m_records.at(ib);
        if (m_sortOrder == SortOldest) {
            if (a.startUtc != b.startUtc) return a.startUtc < b.startUtc;
            return a.recordId < b.recordId;
        }
        if (m_sortOrder == SortMostRounds) {
            const quint32 ra = quint32(m_roundCountOverrides.value(a.directory, int(a.completedRounds)));
            const quint32 rb = quint32(m_roundCountOverrides.value(b.directory, int(b.completedRounds)));
            if (ra != rb) return ra > rb;
            return a.recordId > b.recordId;
        }
        if (a.startUtc != b.startUtc) return a.startUtc > b.startUtc;
        return a.recordId > b.recordId;
    });

    m_visibleRecordCount = matched.size();

    // 3. 按日期分组插入日期头（当按轮次排序时不按日期插头，保持严格轮次降序）
    if (m_sortOrder == SortMostRounds) {
        m_rows.reserve(matched.size());
        for (int idx : matched) {
            RowEntry e;
            e.isHeader = false;
            e.recordIndex = idx;
            m_rows.append(e);
        }
    } else {
        QHash<QString, int> countsByDate;
        for (int idx : matched)
            countsByDate[dateGroupKey(m_records.at(idx))] += 1;

        QString lastDate;
        m_rows.reserve(matched.size() + countsByDate.size());
        for (int idx : matched) {
            const QString ymd = dateGroupKey(m_records.at(idx));
            if (ymd != lastDate) {
                lastDate = ymd;
                RowEntry hdr;
                hdr.isHeader = true;
                hdr.dateTitle = friendlyDateTitle(ymd);
                hdr.dateCount = countsByDate.value(ymd, 0);
                m_rows.append(hdr);
            }
            RowEntry e;
            e.isHeader = false;
            e.recordIndex = idx;
            m_rows.append(e);
        }
    }

    endResetModel();
}

const SmbRecordInfo *RecordListModel::recordAt(const QModelIndex &index) const
{
    const int idx = recordIndexAt(index);
    if (idx < 0 || idx >= m_records.size()) return nullptr;
    return &m_records.at(idx);
}

int RecordListModel::recordIndexAt(const QModelIndex &index) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size()) return -1;
    const auto &row = m_rows.at(index.row());
    return row.isHeader ? -1 : row.recordIndex;
}

QModelIndex RecordListModel::indexForRecordDirectory(const QString &directory) const
{
    if (directory.isEmpty()) return {};
    for (int r = 0; r < m_rows.size(); ++r) {
        if (m_rows.at(r).isHeader) continue;
        const int idx = m_rows.at(r).recordIndex;
        if (idx >= 0 && idx < m_records.size() && m_records.at(idx).directory == directory)
            return index(r, 0);
    }
    return {};
}

QModelIndex RecordListModel::firstRecordIndex() const
{
    for (int r = 0; r < m_rows.size(); ++r) {
        if (!m_rows.at(r).isHeader) return index(r, 0);
    }
    return {};
}

int RecordListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_rows.size();
}

QVariant RecordListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return QVariant();
    const auto &row = m_rows.at(index.row());
    if (role == IsDateHeaderRole) return row.isHeader;
    if (role == DateTitleRole) return row.dateTitle;
    if (role == DateCountRole) return row.dateCount;
    if (role == RecordIndexRole) return row.recordIndex;
    if (row.isHeader) {
        if (role == Qt::DisplayRole)
            return QStringLiteral("%1 (%2)").arg(row.dateTitle).arg(row.dateCount);
        return QVariant();
    }
    const auto &info = m_records.at(row.recordIndex);
    if (role == LoadedScreenRole)
        return m_loadedScreens.value(info.directory, 0);
    if (role == RoundCountOverrideRole)
        return m_roundCountOverrides.value(info.directory, -1);
    if (role == Qt::DisplayRole)
        return QStringLiteral("#%1 %2").arg(info.recordId).arg(recordTypeLabel(info));
    if (role == Qt::ToolTipRole) {
        QString tip = QStringLiteral("测试 #%1 · %2\n开始时刻：%3\n采样率：%4 Sa/s · %5 路")
            .arg(info.recordId)
            .arg(recordTypeLabel(info))
            .arg(formatDisplayDateTime(info.startUtc, QStringLiteral("yyyy-MM-dd HH:mm:ss")))
            .arg(QLocale().toString(info.sampleRate))
            .arg(qPopulationCount(info.channelMask));
        if (info.triggerRun) {
            const int rc = m_roundCountOverrides.value(info.directory, int(info.completedRounds));
            tip += QStringLiteral("\n触发轮次：%1 轮").arg(QLocale().toString(rc));
        }
        if (info.fifoOverflows > 0)
            tip += QStringLiteral("\n⚠ 硬件缓存溢出 %1 次").arg(info.fifoOverflows);
        else if (info.hasEffectiveRateShortfall())
            tip += QStringLiteral("\n⚠ 实测有效采样率低于标称值");
        tip += QStringLiteral("\n目录：%1").arg(info.directory);
        return tip;
    }
    return QVariant();
}

Qt::ItemFlags RecordListModel::flags(const QModelIndex &index) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return Qt::NoItemFlags;
    if (m_rows.at(index.row()).isHeader)
        return Qt::ItemIsEnabled; // 不可选中，仅作日期分组头
    return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
}

// ============================================================================
// RecordCardDelegate — 2-Line Date-Grouped Record Cards
// ============================================================================

RecordCardDelegate::RecordCardDelegate(const RecordListModel *model, QObject *parent)
    : QStyledItemDelegate(parent), m_model(model)
{
}

QSize RecordCardDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const bool isHeader = index.data(RecordListModel::IsDateHeaderRole).toBool();
    return QSize(option.rect.width(), isHeader ? 24 : 56);
}

void RecordCardDelegate::paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    if (!p || !m_model || !index.isValid()) return;
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);

    const bool isHeader = index.data(RecordListModel::IsDateHeaderRole).toBool();
    const QRect r = option.rect;

    if (isHeader) {
        const QString title = index.data(RecordListModel::DateTitleRole).toString();
        const int cnt = index.data(RecordListModel::DateCountRole).toInt();
        QFont f(QStringLiteral("Microsoft YaHei UI"));
        f.setPixelSize(11);
        f.setBold(true);
        p->setFont(f);
        p->setPen(QColor(0x64, 0x7A, 0x94));
        const QString txt = QStringLiteral("%1 · %2 条").arg(title).arg(cnt);
        p->drawText(r.adjusted(6, 2, -6, 0), Qt::AlignVCenter | Qt::AlignLeft, txt);
        const int tw = p->fontMetrics().horizontalAdvance(txt);
        p->setPen(QPen(QColor(0x1B, 0x28, 0x3A), 1.0));
        const int lineX = r.left() + tw + 14;
        if (lineX < r.right() - 8)
            p->drawLine(lineX, r.center().y() + 1, r.right() - 6, r.center().y() + 1);
        p->restore();
        return;
    }

    const SmbRecordInfo *info = m_model->recordAt(index);
    if (!info) {
        p->restore();
        return;
    }

    const bool selected = option.state.testFlag(QStyle::State_Selected);
    const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
    const int loadedScreen = index.data(RecordListModel::LoadedScreenRole).toInt();
    const int roundOverride = index.data(RecordListModel::RoundCountOverrideRole).toInt();
    const int roundCount = (roundOverride >= 0) ? roundOverride : int(info->completedRounds);

    const QRectF card = QRectF(r).adjusted(4.0, 2.5, -4.0, -2.5);

    // 卡片背景与边框
    QColor bg(0x0E, 0x16, 0x22);
    QColor bd(0x1E, 0x2E, 0x42);
    if (selected) {
        bg = QColor(0x12, 0x29, 0x3E);
        bd = QColor(0x38, 0xBD, 0xF8);
    } else if (hovered) {
        bg = QColor(0x13, 0x1F, 0x2F);
        bd = QColor(0x2D, 0x45, 0x62);
    }
    p->setPen(QPen(bd, selected ? 1.2 : 1.0));
    p->setBrush(bg);
    p->drawRoundedRect(card, 6.0, 6.0);

    // 左侧 4px 类型色条
    QColor typeColor(0x34, 0xD3, 0x99); // 连续：翡翠绿
    if (info->triggerRun) typeColor = QColor(0x38, 0xBD, 0xF8); // 触发运行：冰青
    else if (info->finite) typeColor = QColor(0xA7, 0x8B, 0xFA); // 单次触发：浅紫

    p->setPen(Qt::NoPen);
    p->setBrush(typeColor);
    p->drawRoundedRect(QRectF(card.left() + 1.0, card.top() + 5.0, 3.5, card.height() - 10.0), 1.75, 1.75);

    const QRectF inner = card.adjusted(10.0, 5.0, -8.0, -5.0);
    const QRectF line1(inner.left(), inner.top(), inner.width(), 20.0);
    const QRectF line2(inner.left(), inner.top() + 21.0, inner.width(), 19.0);

    // 完整度状态指示点（右侧）
    QColor dotCol(0x34, 0xD3, 0x99); // 完整：绿
    if (info->fifoOverflows > 0 || !info->finalized || info->endStatus != FRAME_STATUS_OK)
        dotCol = QColor(0xF8, 0x71, 0x71); // 异常/丢点：红
    else if (info->hasEffectiveRateShortfall())
        dotCol = QColor(0xFB, 0xBF, 0x24); // 速率偏低：琥珀

    // 右侧时间 + 状态点
    QFont monoFont(QStringLiteral("Consolas"));
    monoFont.setPixelSize(11);
    p->setFont(monoFont);
    const QString timeStr = formatDisplayDateTime(info->startUtc, QStringLiteral("HH:mm:ss"));
    const int timeW = p->fontMetrics().horizontalAdvance(timeStr);
    const qreal dotX = line1.right() - 4.0;
    p->setPen(Qt::NoPen);
    p->setBrush(dotCol);
    p->drawEllipse(QPointF(dotX, line1.center().y()), 3.2, 3.2);

    const qreal timeLeft = dotX - 8.0 - timeW;
    p->setPen(QColor(0x88, 0x9F, 0xB8));
    p->drawText(QRectF(timeLeft, line1.top(), timeW, line1.height()), Qt::AlignVCenter | Qt::AlignRight, timeStr);

    // 左侧 Line 1：#ID + 类型 + 可选「屏 N」胶囊
    qreal leftCursor = line1.left();
    QFont titleFont(QStringLiteral("Microsoft YaHei UI"));
    titleFont.setPixelSize(12);
    titleFont.setBold(true);
    p->setFont(titleFont);
    const QString idTxt = QStringLiteral("#%1 ").arg(info->recordId);
    const int idW = p->fontMetrics().horizontalAdvance(idTxt);
    p->setPen(selected ? QColor(0xF8, 0xFA, 0xFC) : QColor(0xE2, 0xEC, 0xF7));
    p->drawText(QRectF(leftCursor, line1.top(), idW, line1.height()), Qt::AlignVCenter | Qt::AlignLeft, idTxt);
    leftCursor += idW;

    QFont tagFont(QStringLiteral("Microsoft YaHei UI"));
    tagFont.setPixelSize(11);
    tagFont.setBold(false);
    p->setFont(tagFont);
    const QString typeTxt = recordTypeLabel(*info);
    const int typeW = p->fontMetrics().horizontalAdvance(typeTxt);
    p->setPen(typeColor);
    p->drawText(QRectF(leftCursor, line1.top(), typeW, line1.height()), Qt::AlignVCenter | Qt::AlignLeft, typeTxt);
    leftCursor += typeW + 6.0;

    if (loadedScreen > 0 && leftCursor + 36.0 < timeLeft - 4.0) {
        const QString scrTxt = QStringLiteral("屏 %1").arg(loadedScreen);
        QFont scrFont(QStringLiteral("Microsoft YaHei UI"));
        scrFont.setPixelSize(10);
        scrFont.setBold(true);
        p->setFont(scrFont);
        const int sw = p->fontMetrics().horizontalAdvance(scrTxt) + 10;
        const QRectF pill(leftCursor, line1.top() + 2.0, sw, 16.0);
        p->setPen(QPen(QColor(0x38, 0xBD, 0xF8), 1.0));
        p->setBrush(QColor(0x0E, 0x32, 0x4A));
        p->drawRoundedRect(pill, 4.0, 4.0);
        p->setPen(QColor(0xE0, 0xF4, 0xFF));
        p->drawText(pill, Qt::AlignCenter, scrTxt);
    }

    // Line 2：紧凑技术摘要（轮次数 / 采样率×通道 / 触发或异常状态）
    QStringList metaParts;
    if (info->triggerRun) {
        metaParts << QStringLiteral("%1 轮").arg(QLocale().toString(roundCount));
    }
    metaParts << QStringLiteral("%1×%2ch").arg(shortRateStr(info->sampleRate)).arg(qPopulationCount(info->channelMask));
    if (info->finite) {
        const QString td = shortTrigDesc(*info);
        if (!td.isEmpty()) metaParts << td;
        else metaParts << shortPointsStr(info->configuredPoints);
    }
    if (info->fifoOverflows > 0) {
        metaParts << QStringLiteral("⚠ 丢点(%1)").arg(info->fifoOverflows);
    } else if (!info->finalized) {
        metaParts << QStringLiteral("未收尾");
    } else if (info->endStatus != FRAME_STATUS_OK) {
        metaParts << QStringLiteral("已中断");
    } else if (info->hasEffectiveRateShortfall()) {
        metaParts << QStringLiteral("⚠ 速率偏低");
    }

    QFont metaFont(QStringLiteral("Consolas"));
    metaFont.setPixelSize(11);
    p->setFont(metaFont);
    const QString metaStr = p->fontMetrics().elidedText(
        metaParts.join(QStringLiteral(" · ")), Qt::ElideRight, int(line2.width()));
    p->setPen(RecordListModel::isAnomalyRecord(*info) ? QColor(0xFB, 0xBF, 0x24) : QColor(0x7E, 0x95, 0xAE));
    p->drawText(line2, Qt::AlignVCenter | Qt::AlignLeft, metaStr);

    p->restore();
}
