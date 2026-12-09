#include "round_table_model.h"
#include "frame_def.h"

#include <QBrush>
#include <QColor>
#include <QFont>
#include <QLocale>
#include <QPainter>
#include <algorithm>
#include <cmath>

namespace {

QString formatDeltaShort(qint64 deltaNs)
{
    if (deltaNs < 0) return QStringLiteral("—");
    const double us = double(deltaNs) / 1000.0;
    if (us < 1000.0) return QStringLiteral("+%1 µs").arg(us, 0, 'f', us < 10.0 ? 1 : 0);
    const double ms = us / 1000.0;
    if (ms < 1000.0) return QStringLiteral("+%1 ms").arg(ms, 0, 'f', ms < 10.0 ? 2 : 1);
    const double s = ms / 1000.0;
    if (s < 60.0) return QStringLiteral("+%1 s").arg(s, 0, 'f', 2);
    const int mins = int(s / 60.0);
    const double rem = s - mins * 60.0;
    return QStringLiteral("+%1m%2s").arg(mins).arg(rem, 0, 'f', 0);
}

QString eventLabelText(int ev, bool valid)
{
    if (!valid && ev == 0) return QStringLiteral("…");
    switch (ev) {
    case FRAME_TRIGGER_EVENT_EDGE:     return QStringLiteral("边沿");
    case FRAME_TRIGGER_EVENT_AUTO:     return QStringLiteral("自动");
    case FRAME_TRIGGER_EVENT_FORCED:   return QStringLiteral("强制");
    case FRAME_TRIGGER_EVENT_SOFTWARE: return QStringLiteral("软触");
    default:                           return QStringLiteral("触发");
    }
}

bool matchesFilter(RoundTableModel::EventFilter f, const SmbRoundMeta &m)
{
    switch (f) {
    case RoundTableModel::EventAll:    return true;
    case RoundTableModel::EventEdge:   return m.triggerEvent == FRAME_TRIGGER_EVENT_EDGE;
    case RoundTableModel::EventAuto:   return m.triggerEvent == FRAME_TRIGGER_EVENT_AUTO;
    case RoundTableModel::EventForced:
        return m.triggerEvent == FRAME_TRIGGER_EVENT_FORCED ||
               m.triggerEvent == FRAME_TRIGGER_EVENT_SOFTWARE;
    default: return true;
    }
}

} // namespace

RoundTableModel::RoundTableModel(QObject *parent)
    : QAbstractTableModel(parent)
{
}

void RoundTableModel::setRecordContext(const SmbRecordInfo &info,
                                       const std::shared_ptr<const QVector<SmbRoundMeta>> &rounds,
                                       bool allMetadataLoaded)
{
    const int newCount = rounds ? rounds->size() : 0;
    if (m_info.directory == info.directory &&
        m_rounds.get() == rounds.get() &&
        m_allMetaLoaded == allMetadataLoaded &&
        m_counts[EventAll] == newCount) {
        m_info = info;
        return;
    }
    m_info = info;
    m_rounds = rounds;
    m_allMetaLoaded = allMetadataLoaded;
    rebuildVisibleIndices();
}

void RoundTableModel::notifyRoundUpdated(quint32 round)
{
    if (!m_rounds) return;
    if (m_filter != EventAll) {
        rebuildVisibleIndices();
        return;
    }
    // EventAll 模式下总行数不变，仅原地重算计数并刷新单行，零 beginResetModel！
    for (int i = 0; i < EventFilterCount; ++i) m_counts[i] = 0;
    const int n = m_rounds->size();
    m_counts[EventAll] = n;
    for (int i = 0; i < n; ++i) {
        const auto &m = m_rounds->at(i);
        if (m.triggerEvent == FRAME_TRIGGER_EVENT_EDGE) ++m_counts[EventEdge];
        else if (m.triggerEvent == FRAME_TRIGGER_EVENT_AUTO) ++m_counts[EventAuto];
        else if (m.triggerEvent == FRAME_TRIGGER_EVENT_FORCED ||
                 m.triggerEvent == FRAME_TRIGGER_EVENT_SOFTWARE) ++m_counts[EventForced];
    }
    const int row = rowForRound(round);
    if (row >= 0 && row < m_visibleIndices.size())
        emit dataChanged(index(row, 0), index(row, ColumnCount - 1));
}

void RoundTableModel::clear()
{
    beginResetModel();
    m_info = {};
    m_rounds.reset();
    m_visibleIndices.clear();
    m_activeRound = 0;
    m_allMetaLoaded = false;
    for (int i = 0; i < EventFilterCount; ++i) m_counts[i] = 0;
    endResetModel();
}

void RoundTableModel::setEventFilter(EventFilter filter)
{
    if (m_filter == filter) return;
    m_filter = filter;
    rebuildVisibleIndices();
}

void RoundTableModel::setActiveRound(quint32 round)
{
    if (m_activeRound == round) return;
    const int oldRow = rowForRound(m_activeRound);
    m_activeRound = round;
    const int newRow = rowForRound(m_activeRound);
    if (oldRow >= 0 && oldRow < m_visibleIndices.size())
        emit dataChanged(index(oldRow, 0), index(oldRow, ColumnCount - 1), {IsActiveRoundRole, Qt::FontRole, Qt::BackgroundRole});
    if (newRow >= 0 && newRow < m_visibleIndices.size())
        emit dataChanged(index(newRow, 0), index(newRow, ColumnCount - 1), {IsActiveRoundRole, Qt::FontRole, Qt::BackgroundRole});
}

void RoundTableModel::refreshDisplayTimeZone()
{
    if (!m_visibleIndices.isEmpty())
        emit dataChanged(index(0, ColTime), index(m_visibleIndices.size() - 1, ColTime), {Qt::DisplayRole});
}

int RoundTableModel::eventCount(EventFilter filter) const
{
    const int i = int(filter);
    return (i >= 0 && i < EventFilterCount) ? m_counts[i] : 0;
}

void RoundTableModel::rebuildVisibleIndices()
{
    beginResetModel();
    m_visibleIndices.clear();
    for (int i = 0; i < EventFilterCount; ++i) m_counts[i] = 0;
    if (m_rounds && !m_rounds->isEmpty()) {
        const int n = m_rounds->size();
        m_counts[EventAll] = n;
        m_visibleIndices.reserve(n);
        for (int i = 0; i < n; ++i) {
            const auto &m = m_rounds->at(i);
            if (m.triggerEvent == FRAME_TRIGGER_EVENT_EDGE) ++m_counts[EventEdge];
            else if (m.triggerEvent == FRAME_TRIGGER_EVENT_AUTO) ++m_counts[EventAuto];
            else if (m.triggerEvent == FRAME_TRIGGER_EVENT_FORCED ||
                     m.triggerEvent == FRAME_TRIGGER_EVENT_SOFTWARE) ++m_counts[EventForced];

            if (matchesFilter(m_filter, m))
                m_visibleIndices.append(i);
        }
    }
    endResetModel();
}

quint32 RoundTableModel::roundAtRow(int row) const
{
    if (!m_rounds || row < 0 || row >= m_visibleIndices.size()) return 0;
    const int idx = m_visibleIndices.at(row);
    return (idx >= 0 && idx < m_rounds->size()) ? m_rounds->at(idx).round : 0;
}

const SmbRoundMeta *RoundTableModel::metaAtRow(int row) const
{
    if (!m_rounds || row < 0 || row >= m_visibleIndices.size()) return nullptr;
    const int idx = m_visibleIndices.at(row);
    return (idx >= 0 && idx < m_rounds->size()) ? &m_rounds->at(idx) : nullptr;
}

int RoundTableModel::rowForRound(quint32 round) const
{
    if (!m_rounds || round == 0 || m_visibleIndices.isEmpty()) return -1;
    // m_rounds 按 round 升序，因此 m_visibleIndices 对应的 round 也严格升序，二分 O(log N)
    const auto it = std::lower_bound(m_visibleIndices.cbegin(), m_visibleIndices.cend(), round,
        [this](int idx, quint32 target) { return m_rounds->at(idx).round < target; });
    if (it != m_visibleIndices.cend() && m_rounds->at(*it).round == round)
        return int(it - m_visibleIndices.cbegin());
    return -1;
}

int RoundTableModel::findRowByQuery(const QString &query) const
{
    if (!m_rounds || m_visibleIndices.isEmpty()) return -1;
    QString q = query.trimmed();
    if (q.isEmpty()) return -1;
    if (q.startsWith(QLatin1Char('#'))) q.remove(0, 1);

    // 1) 纯数字：精确匹配轮号（或最接近的后续轮号）
    bool okNum = false;
    const quint32 rNum = q.toUInt(&okNum);
    if (okNum && rNum > 0) {
        const auto it = std::lower_bound(m_visibleIndices.cbegin(), m_visibleIndices.cend(), rNum,
            [this](int idx, quint32 target) { return m_rounds->at(idx).round < target; });
        if (it != m_visibleIndices.cend())
            return int(it - m_visibleIndices.cbegin());
        return m_visibleIndices.size() - 1;
    }

    // 2) 时间前缀匹配（如 "14:25:10" / "14:25"）
    for (int row = 0; row < m_visibleIndices.size(); ++row) {
        const auto &m = m_rounds->at(m_visibleIndices.at(row));
        if (m.triggerEpochNs < 0) continue;
        const QString clk = formatDisplayEpochNsClock(m_info.toUtcEpochNs(m.triggerEpochNs), 3, false);
        if (clk.contains(q, Qt::CaseInsensitive))
            return row;
    }
    return -1;
}

int RoundTableModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_visibleIndices.size();
}

int RoundTableModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : ColumnCount;
}

QVariant RoundTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole) return QVariant();
    switch (section) {
    case ColRound: return QStringLiteral("#");
    case ColTime:  return QStringLiteral("触发时刻");
    case ColDelta: return QStringLiteral("Δ上轮");
    case ColEvent: return QStringLiteral("事件");
    default:       return QVariant();
    }
}

QVariant RoundTableModel::data(const QModelIndex &index, int role) const
{
    if (!m_rounds || !index.isValid() || index.row() < 0 || index.row() >= m_visibleIndices.size())
        return QVariant();
    const int idx = m_visibleIndices.at(index.row());
    const auto &m = m_rounds->at(idx);
    const bool isActive = (m.round == m_activeRound);

    if (role == RoundNumberRole) return m.round;
    if (role == TriggerEventRole) return m.triggerEvent;
    if (role == IsActiveRoundRole) return isActive;
    if (role == MetaValidRole) return m.valid;

    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        case ColRound:
            return QString::number(m.round);
        case ColTime:
            if (m.triggerEpochNs >= 0)
                return formatDisplayEpochNsClock(m_info.toUtcEpochNs(m.triggerEpochNs), 3, false);
            return m.valid ? QStringLiteral("—") : QStringLiteral("…");
        case ColDelta:
            if (idx > 0 && m.triggerEpochNs >= 0 && m_rounds->at(idx - 1).triggerEpochNs >= 0)
                return formatDeltaShort(m.triggerEpochNs - m_rounds->at(idx - 1).triggerEpochNs);
            return QStringLiteral("—");
        case ColEvent:
            return eventLabelText(m.triggerEvent, m.valid);
        default:
            return QVariant();
        }
    }

    if (role == Qt::FontRole) {
        static const QFont kYaHei = []() { QFont f(QStringLiteral("Microsoft YaHei UI")); f.setPixelSize(11); return f; }();
        static const QFont kYaHeiBold = []() { QFont f(QStringLiteral("Microsoft YaHei UI")); f.setPixelSize(11); f.setBold(true); return f; }();
        static const QFont kMono = []() { QFont f(QStringLiteral("Consolas")); f.setPixelSize(11); return f; }();
        static const QFont kMonoBold = []() { QFont f(QStringLiteral("Consolas")); f.setPixelSize(11); f.setBold(true); return f; }();
        if (index.column() == ColEvent) return isActive ? kYaHeiBold : kYaHei;
        return isActive ? kMonoBold : kMono;
    }

    if (role == Qt::TextAlignmentRole) {
        if (index.column() == ColRound) return int(Qt::AlignRight | Qt::AlignVCenter);
        if (index.column() == ColEvent) return int(Qt::AlignCenter);
        return int(Qt::AlignLeft | Qt::AlignVCenter);
    }

    if (role == Qt::ForegroundRole) {
        static const QBrush kActiveRoundBrush(QColor(0x38, 0xBD, 0xF8));
        static const QBrush kDeltaBrush(QColor(0x7E, 0x95, 0xAE));
        static const QBrush kTimeActiveBrush(QColor(0xF1, 0xF5, 0xF9));
        static const QBrush kTimeBrush(QColor(0xC8, 0xD8, 0xE8));
        static const QBrush kDefaultBrush(QColor(0xD5, 0xE3, 0xF0));
        if (isActive && index.column() == ColRound) return kActiveRoundBrush;
        if (index.column() == ColDelta) return kDeltaBrush;
        if (index.column() == ColTime) return isActive ? kTimeActiveBrush : kTimeBrush;
        return kDefaultBrush;
    }

    if (role == Qt::BackgroundRole && isActive) {
        static const QBrush kActiveBgBrush(QColor(0x11, 0x2B, 0x42));
        return kActiveBgBrush;
    }

    if (role == Qt::ToolTipRole) {
        QString tip = QStringLiteral("第 %1 轮 · %2")
            .arg(QLocale().toString(m.round), eventLabelText(m.triggerEvent, m.valid));
        if (m.triggerEpochNs >= 0) {
            tip += QStringLiteral("\n触发时刻：%1")
                .arg(formatDisplayEpochNsIso(m_info.toUtcEpochNs(m.triggerEpochNs)));
        }
        if (m.pointsPerChannel > 0)
            tip += QStringLiteral("\n点数：%1 点/路").arg(QLocale().toString(m.pointsPerChannel));
        return tip;
    }

    return QVariant();
}

// ============================================================================
// RoundEventBadgeDelegate — 彩色事件胶囊列绘制
// ============================================================================

RoundEventBadgeDelegate::RoundEventBadgeDelegate(QObject *parent)
    : QStyledItemDelegate(parent)
{
}

void RoundEventBadgeDelegate::paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    if (!p || !index.isValid()) return;
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);

    // 绘制选中/活动/交替底色
    if (option.state.testFlag(QStyle::State_Selected)) {
        p->fillRect(option.rect, QColor(0x16, 0x3D, 0x5C));
    } else if (index.data(RoundTableModel::IsActiveRoundRole).toBool()) {
        p->fillRect(option.rect, QColor(0x11, 0x2B, 0x42));
    } else if (option.state.testFlag(QStyle::State_MouseOver)) {
        p->fillRect(option.rect, QColor(0x14, 0x22, 0x34));
    } else if (index.row() % 2 == 1) {
        p->fillRect(option.rect, QColor(0x0D, 0x15, 0x22));
    } else {
        p->fillRect(option.rect, QColor(0x09, 0x10, 0x1A));
    }

    const int ev = index.data(RoundTableModel::TriggerEventRole).toInt();
    const bool valid = index.data(RoundTableModel::MetaValidRole).toBool();
    const QString text = eventLabelText(ev, valid);

    QColor fg(0x94, 0xA3, 0xB8), bg(0x16, 0x20, 0x2E), bd(0x2A, 0x3A, 0x4E);
    if (ev == FRAME_TRIGGER_EVENT_EDGE) {
        fg = QColor(0x38, 0xBD, 0xF8);
        bg = QColor(0x0D, 0x29, 0x3D);
        bd = QColor(0x1D, 0x67, 0x8F);
    } else if (ev == FRAME_TRIGGER_EVENT_AUTO) {
        fg = QColor(0xFB, 0xBF, 0x24);
        bg = QColor(0x2B, 0x20, 0x0E);
        bd = QColor(0x73, 0x52, 0x1B);
    } else if (ev == FRAME_TRIGGER_EVENT_FORCED) {
        fg = QColor(0xFB, 0x92, 0x3C);
        bg = QColor(0x2E, 0x1B, 0x0E);
        bd = QColor(0x7C, 0x46, 0x1C);
    }

    const QRectF pill = QRectF(option.rect).adjusted(5.0, 3.0, -5.0, -3.0);
    p->setPen(QPen(bd, 1.0));
    p->setBrush(bg);
    p->drawRoundedRect(pill, 4.0, 4.0);

    QFont f(QStringLiteral("Microsoft YaHei UI"));
    f.setPixelSize(10);
    f.setBold(true);
    p->setFont(f);
    p->setPen(fg);
    p->drawText(pill, Qt::AlignCenter, text);
    p->restore();
}
