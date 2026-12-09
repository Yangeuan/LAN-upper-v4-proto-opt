#ifndef SCOPE_CURSOR_H
#define SCOPE_CURSOR_H

#include <QColor>
#include <QPointF>
#include <QString>
#include <QVector>
#include <limits>
#include <utility>

constexpr int kMaxCursorGroups = 4;

enum class CursorAnchor : int {
    Waveform = 0,
    Screen = 1
};

enum class CursorSnapTarget : int {
    PeakValley = 0,
    Rising10_90 = 1,
    Falling90_10 = 2
};

struct CursorGroup {
    int id = 1;
    bool enabled = true;
    int mode = 0; // 0=Off, 1=X, 2=Y, 3=XY, 4=Track
    int sourceA = 0;
    int sourceB = 0;
    bool sameSource = true;
    bool linkDelta = false;

    double timeAMs = 0.0;
    double timeBMs = 0.0;
    double voltA = 0.0;
    double voltB = 0.0;
    bool timeInitialized = false;
    bool voltInitialized = false;

    double screenRatioXA = 0.30;
    double screenRatioXB = 0.70;
    double screenRatioYA = 1.0 / 3.0;
    double screenRatioYB = -1.0 / 3.0;

    double xyXA = -1.0;
    double xyXB = 1.0;
    double xyYA = 1.0;
    double xyYB = -1.0;
    bool xyInitialized = false;

    int effectiveSourceB() const { return sameSource ? sourceA : sourceB; }
    bool showsX() const { return enabled && (mode == 1 || mode == 3 || mode == 4); }
    bool showsY() const { return enabled && (mode == 2 || mode == 3); }
};

struct CursorProbeRow {
    int source = 0;
    QString label;
    QColor color;
    QString unit = QStringLiteral("V");
    bool validA = false;
    bool validB = false;
    double valA = std::numeric_limits<double>::quiet_NaN();
    double valB = std::numeric_limits<double>::quiet_NaN();
};

// 精确引用某一组光标中的某一条垂直时间光标（如 A1 / B1 / A2 / B2）
struct CursorRef {
    int groupId = 0;   // 1..kMaxCursorGroups；0 表示未指定（跟随默认/活动组）
    int cursorId = 0;  // 1=A, 2=B；0 表示未指定

    bool isValid() const
    {
        return groupId >= 1 && groupId <= kMaxCursorGroups && (cursorId == 1 || cursorId == 2);
    }
    QString shortLabel() const
    {
        if (!isValid()) return QStringLiteral("--");
        return QStringLiteral("%1%2")
            .arg(cursorId == 1 ? QLatin1Char('A') : QLatin1Char('B'))
            .arg(groupId);
    }
    bool operator==(const CursorRef &other) const
    {
        return groupId == other.groupId && cursorId == other.cursorId;
    }
    bool operator!=(const CursorRef &other) const { return !(*this == other); }
};

// 画布当前已激活的一条时间光标摘要（供测量表选择器与读数视图复用）
struct ActiveTimeCursorInfo {
    CursorRef ref;
    int groupIndex = 0;
    QString shortLabel;
    QColor color;
    double timeMs = 0.0;          // 相对 T0 的时间 (ms)
    bool hasAbsoluteTime = false;
    qint64 utcEpochNs = -1;
    bool hasSampleIndex = false;
    quint64 sampleIndex = 0;
    bool isActiveGroup = false;
};

// 某一通道在指定时间光标处的瞬时采样读数
struct CursorChannelSample {
    bool valid = false;
    double value = std::numeric_limits<double>::quiet_NaN();
    bool hasSlope = false;
    double slopePerSec = std::numeric_limits<double>::quiet_NaN();
    bool hasT0Delta = false;
    double deltaFromT0 = std::numeric_limits<double>::quiet_NaN();
    bool approximate = false;     // SMB 远景概览桶均值标记
};

struct CursorGroupReadout {
    int groupIndex = 0;
    int groupId = 1;
    int mode = 0;
    bool xyPlotMode = false;
    int sourceA = 0;
    int sourceB = 0;
    bool validA = false;
    bool validB = false;
    double xA = 0.0;
    double xB = 0.0;
    double yA = 0.0;
    double yB = 0.0;
    QString unitX = QStringLiteral("s");
    QString unitY = QStringLiteral("V");
    double deltaX = 0.0;
    double invDeltaX = 0.0;
    double deltaY = 0.0;
    double slope = 0.0;
    bool hasPolar = false;
    double rA = 0.0;
    double thetaADeg = 0.0;
    double rB = 0.0;
    double thetaBDeg = 0.0;
    double deltaR = 0.0;
    double deltaThetaDeg = 0.0;
    QVector<CursorProbeRow> allChannelProbes;
};

struct CursorWorkspaceState {
    QVector<CursorGroup> groups;
    int activeGroup = 0;
    CursorAnchor anchor = CursorAnchor::Waveform;
    bool trackAllVisible = false;
    bool showReadoutCard = true;
    QPointF cardNormPos = QPointF(-1.0, -1.0);

    CursorWorkspaceState();
    static CursorWorkspaceState makeDefault();
    void normalize();
};

QString cursorSourceLabel(int src);
std::pair<QColor, QColor> cursorGroupColors(int groupId);
QString formatSlopeSi(double slope, const QString &yUnit, bool isTimeX);

#endif // SCOPE_CURSOR_H
