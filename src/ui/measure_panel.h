#ifndef MEASURE_PANEL_H
#define MEASURE_PANEL_H

#include "scope_cursor.h"
#include "scope_dsp.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFrame>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QToolButton>
#include <QVector>
#include <QWidget>

class QResizeEvent;
class WaveformModel;

// 测量表统一模式（0..3 与 WaveformWidget::MeasureRange 序号严格一致，4..6 为光标读数模式）
enum class MeasureTableMode : int {
    Recent            = 0, // 最近样点（区间统计）
    View              = 1, // 当前视窗（区间统计）
    Cursors           = 2, // 光标之间（显式起止光标区间统计）
    Whole             = 3, // 全部样点（区间统计）
    SingleCursor      = 4, // 单光标读数（单条光标上所有通道瞬时值）
    CursorPairCompare = 5, // 双光标对比（两条光标上所有通道值 / ΔV / 斜率）
    AllCursors        = 6  // 全部光标（所有激活时间光标 × 全部通道矩阵）
};

struct CursorReadoutRowInput {
    int channel = 0;
    QString label;
    QColor color;
    QString unit = QStringLiteral("V");
    QVector<CursorChannelSample> samples; // 与 shownCursors 一一对应
};

class MeasurePanel : public QWidget
{
    Q_OBJECT
public:
    explicit MeasurePanel(QWidget *parent = nullptr);

    QTableWidget *tableWidget() const { return m_table; }
    QComboBox *rangeCombo() const { return m_rangeCombo; }
    QComboBox *singleCursorCombo() const { return m_singleCursorCombo; }
    QComboBox *cursorStartCombo() const { return m_cursorStartCombo; }
    QComboBox *cursorEndCombo() const { return m_cursorEndCombo; }
    QPushButton *enableCursorButton() const { return m_enableCursorBtn; }
    QLabel *cursorMetaLabel() const { return m_cursorMetaLabel; }
    QLabel *cursorWarnLabel() const { return m_cursorWarnLabel; }
    QPushButton *copyReadoutButton() const { return m_copyReadoutBtn; }
    QPushButton *exportReadoutButton() const { return m_exportReadoutBtn; }

    MeasureTableMode tableMode() const;
    void setTableMode(MeasureTableMode mode);
    bool isCursorReadoutMode() const;
    bool isCursorIntervalMode() const;
    bool usesCursorPair() const;

    // 显式光标绑定查询与同步
    bool followLastCursor() const { return m_followLastCursor; }
    CursorRef preferredSingleCursor() const { return m_singleCursorRef; }
    CursorRef preferredStartCursor() const { return m_pairStartRef; }
    CursorRef preferredEndCursor() const { return m_pairEndRef; }
    CursorRef resolvedSingleCursor() const { return m_resolvedSingleRef; }
    CursorRef resolvedStartCursor() const { return m_resolvedStartRef; }
    CursorRef resolvedEndCursor() const { return m_resolvedEndRef; }
    void setCursorBinding(const CursorRef &singleRef, bool followLast,
                          const CursorRef &startRef, const CursorRef &endRef);
    void syncAvailableCursors(const QVector<ActiveTimeCursorInfo> &cursors,
                              const QStringList &timeLabels,
                              const CursorRef &lastInteracted);
    void setCursorIntervalMeta(const QString &metaText, const QString &warnText = QString(),
                               bool showEnableButton = false);

    QList<MeasureMetric> enabledMetrics() const { return m_enabledMetrics; }
    quint32 enabledMetricMask() const;
    void setEnabledMetrics(const QList<MeasureMetric> &metrics);

    bool statsEnabled() const { return m_statsCheck->isChecked(); }
    void setStatsEnabled(bool on);
    void resetStats();

    bool dualEnabled() const { return m_dualCheck->isChecked(); }
    int dualChannelA() const { return m_dualComboA->currentIndex(); }
    int dualChannelB() const { return m_dualComboB->currentIndex(); }
    QWidget *dualContainer() const { return m_dualBox; }

    void setScopeTag(const QString &text, const QString &tip = QString());
    void beginRowCount(int rows);
    void updateRow(int row, int ch, const QString &label, const QColor &color,
                   const QString &unit, const ScopeMeasureResult &result,
                   bool recordStats, const QString &tip = QString());
    void updateCursorReadoutTable(const QVector<ActiveTimeCursorInfo> &shownCursors,
                                  const QStringList &cursorTimeLabels,
                                  const QVector<CursorReadoutRowInput> &rows,
                                  const QString &metaText,
                                  const QString &warnText = QString(),
                                  bool showEnableButton = false);
    void updateDualResult(const QVector<double> &a, const QVector<double> &b, double sampleRate);
    void applyDualResult(const DualMeasureResult &res);
    void clearDualResult();
    void setDualSupported(bool supported);

    QString formatCursorReadoutText(bool csv = false) const;
    bool exportCursorReadoutCsv(const QString &filePath, QString *errOut = nullptr) const;
    void clearActiveCallout();

signals:
    void metricsChanged();
    void statsToggled(bool enabled);
    void dualConfigChanged();
    void rangeIndexChanged(int index);
    void cursorSelectionChanged();
    void enableTimeCursorRequested();
    void statusNotice(const QString &message);
    void metricCalloutRequested(int channel, MeasureMetric metric, bool active);

protected:
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void rebuildColumns();
    void updateModeControlVisibility();
    void updateColumnSizing();
    void syncMetricMenuChecks();
    void copyCursorReadoutToClipboard();
    void onExportCursorReadoutClicked();
    static int encodeCursorRef(const CursorRef &ref);
    static CursorRef decodeCursorRef(int code);

    QLabel *m_scopeTag = nullptr;
    QComboBox *m_rangeCombo = nullptr;
    QComboBox *m_singleCursorCombo = nullptr;
    QWidget *m_cursorPairBox = nullptr;
    QComboBox *m_cursorStartCombo = nullptr;
    QComboBox *m_cursorEndCombo = nullptr;
    QLabel *m_cursorMetaLabel = nullptr;
    QToolButton *m_metricBtn = nullptr;
    QList<QAction *> m_metricActions;
    QCheckBox *m_statsCheck = nullptr;
    QPushButton *m_resetStatsBtn = nullptr;
    QCheckBox *m_dualCheck = nullptr;
    QPushButton *m_copyReadoutBtn = nullptr;
    QPushButton *m_exportReadoutBtn = nullptr;
    QWidget *m_dualBox = nullptr;
    QComboBox *m_dualComboA = nullptr;
    QComboBox *m_dualComboB = nullptr;
    QLabel *m_dualResultLabel = nullptr;
    QFrame *m_cursorWarnBar = nullptr;
    QLabel *m_cursorWarnLabel = nullptr;
    QPushButton *m_enableCursorBtn = nullptr;
    QTableWidget *m_table = nullptr;

    QList<MeasureMetric> m_enabledMetrics;
    MeasurementStatsAccumulator m_stats;
    bool m_syncing = false;
    bool m_dualSupported = true;
    bool m_tableInReadoutLayout = false;

    // 显式光标绑定状态
    bool m_followLastCursor = true;
    CursorRef m_singleCursorRef;
    CursorRef m_pairStartRef;
    CursorRef m_pairEndRef;
    CursorRef m_resolvedSingleRef;
    CursorRef m_resolvedStartRef;
    CursorRef m_resolvedEndRef;
    bool m_deferredCursorComboSync = false;
    QVector<ActiveTimeCursorInfo> m_cachedCursors;
    QStringList m_cachedTimeLabels;
    CursorRef m_cachedLastInteracted;

    // 导出/复制缓存（仅光标读数模式）
    QString m_lastReadoutMeta;
    QStringList m_lastReadoutHeaders;
    QVector<QStringList> m_lastReadoutRows;

    // 按需统计悬浮提示缓存（避免 32ch 每帧为 200+ 单元格构造 toolTip 触发 Qt model 通知风暴）
    QVector<int> m_rowChannels;
    QVector<QString> m_rowUnits;
    QVector<int> m_rowPoints;
    QVector<QString> m_rowCustomTips;
    int m_calloutCh = -1;
    MeasureMetric m_calloutMetric = MeasureMetric::Vpp;
};

#endif // MEASURE_PANEL_H
