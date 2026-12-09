#include "scope_cursor.h"

#include "scope_dsp.h"
#include "waveformmodel.h"

#include <QSet>
#include <cmath>

namespace {
constexpr int kMaxCursorSourceIdx = WaveformModel::kMathChannelIndex + WaveformModel::kRefCount;
} // namespace

CursorWorkspaceState::CursorWorkspaceState()
{
    groups.append(CursorGroup{});
}

CursorWorkspaceState CursorWorkspaceState::makeDefault()
{
    return CursorWorkspaceState();
}

void CursorWorkspaceState::normalize()
{
    if (groups.isEmpty())
        groups.append(CursorGroup{});
    if (groups.size() > kMaxCursorGroups)
        groups.resize(kMaxCursorGroups);

    QSet<int> usedIds;
    for (int i = 0; i < groups.size(); ++i) {
        CursorGroup &g = groups[i];
        if (g.id < 1 || g.id > kMaxCursorGroups || usedIds.contains(g.id)) {
            int cand = 1;
            while (cand <= kMaxCursorGroups && usedIds.contains(cand))
                ++cand;
            g.id = qBound(1, cand, kMaxCursorGroups);
        }
        usedIds.insert(g.id);
        g.mode = qBound(0, g.mode, 4);
        g.sourceA = qBound(0, g.sourceA, kMaxCursorSourceIdx);
        g.sourceB = qBound(0, g.sourceB, kMaxCursorSourceIdx);
        if (g.sameSource)
            g.sourceB = g.sourceA;
        g.screenRatioXA = qBound(0.0, g.screenRatioXA, 1.0);
        g.screenRatioXB = qBound(0.0, g.screenRatioXB, 1.0);
        g.screenRatioYA = qBound(-1.0, g.screenRatioYA, 1.0);
        g.screenRatioYB = qBound(-1.0, g.screenRatioYB, 1.0);
    }

    activeGroup = qBound(0, activeGroup, groups.size() - 1);
    anchor = (anchor == CursorAnchor::Screen) ? CursorAnchor::Screen : CursorAnchor::Waveform;
}

QString cursorSourceLabel(int src)
{
    if (src >= 0 && src < static_cast<int>(WD6522_CHANNEL_COUNT))
        return QStringLiteral("CH%1").arg(src);
    if (src == WaveformModel::kMathChannelIndex)
        return QStringLiteral("M1");
    const int refIdx = src - (WaveformModel::kMathChannelIndex + 1);
    if (refIdx >= 0 && refIdx < WaveformModel::kRefCount)
        return QStringLiteral("REF%1").arg(refIdx + 1);
    return QStringLiteral("CH0");
}

std::pair<QColor, QColor> cursorGroupColors(int groupId)
{
    switch (groupId) {
    case 2:
        return {QColor(QStringLiteral("#FF7AC6")), QColor(QStringLiteral("#A5B4FF"))};
    case 3:
        return {QColor(QStringLiteral("#65E0A2")), QColor(QStringLiteral("#FFB35C"))};
    case 4:
        return {QColor(QStringLiteral("#C792EA")), QColor(QStringLiteral("#82D9FF"))};
    case 1:
    default:
        return {QColor(QStringLiteral("#FFE400")), QColor(QStringLiteral("#00E5FF"))};
    }
}

QString formatSlopeSi(double slope, const QString &yUnit, bool isTimeX)
{
    if (!std::isfinite(slope))
        return QStringLiteral("--");
    const QString unit = yUnit.trimmed().isEmpty() ? QStringLiteral("V") : yUnit.trimmed();
    if (!isTimeX)
        return QString::number(slope, 'g', 4);

    const double absS = std::fabs(slope); // yUnit / s
    if (absS >= 1e9)
        return QStringLiteral("%1 %2/ns").arg(slope / 1e9, 0, 'f', 3).arg(unit);
    if (absS >= 1e6)
        return QStringLiteral("%1 %2/µs").arg(slope / 1e6, 0, 'f', 3).arg(unit);
    if (absS >= 1e3)
        return QStringLiteral("%1 %2/ms").arg(slope / 1e3, 0, 'f', 3).arg(unit);
    return QStringLiteral("%1 %2/s").arg(ScopeDsp::formatSiValue(slope, QString(), 4).trimmed(), unit);
}
