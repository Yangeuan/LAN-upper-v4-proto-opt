#ifndef PARAMETERPANEL_H
#define PARAMETERPANEL_H

#include "scope_cursor.h"
#include "scope_dsp.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QGroupBox>
#include <QLabel>
#include <QPushButton>
#include <QWidget>

class WaveformWidget;

class ParameterPanel : public QWidget
{
    Q_OBJECT
public:
    enum class Mode { Scope, Recording, FileReplay, RecordReplay };
    explicit ParameterPanel(QWidget *parent = nullptr);
    ~ParameterPanel() override = default;

    void bindWidget(WaveformWidget *w);
    void clearBinding() { bindWidget(nullptr); }
    WaveformWidget *bound() const { return m_bound; }

    QWidget *acqDisplayPane() const { return m_acqDisplayPane; }
    QWidget *mathPane() const { return m_mathPane; }
    QWidget *cursorPane() const { return m_cursorPane; }

    // ---- 状态回灌 ----
    void setTriggerChannelCount(int count);
    void syncTriggerUi(int mode, int source, int edge, double level);
    void syncPulseRangeUi(double minUs, double maxUs);
    void setTriggerConfiguration(bool locked, const QString &hint);
    void setTriggerPolicy(bool automatic, bool available);
    void setForceTriggerAvailable(bool visible, bool enabled, const QString &hint);
    void setTrigStateText(const QString &text);
    void syncAcqDisplayUi(AcqProcessMode proc, int avgCount, TraceRenderMode render,
                          int persistMs, bool xy, int xyX, int xyY, bool autoRoll);
    void syncAxisScaleUi(double timeScaleMs, double hPosMs,
                         double vPerDiv, double vOffsetVal,
                         bool perChannel, const QString &vertTargetLabel,
                         const QString &vertUnit);
    void syncMathUi(const MathConfig &cfg);
    void syncFftUi(const FftConfig &cfg);
    void syncRefUi(int slot, bool valid, bool visible, const QString &label);
    void syncTrackSourceUi(int ch);
    void syncCursorUiFromWidget();
    void refreshCursorSources();
    void setMode(Mode mode, bool triggered = true, bool archive = false);
    void setRecordingStatus(const QString &text, bool warning = false);

    // 供测试 / 外部检查控件
    QWidget *pulseRangeRow() const { return m_pulseRangeRow; }
    QWidget *pulseRangeLabel() const { return m_pulseRangeLabel; }
    QWidget *mathBox() const { return m_mathBox; }
    QWidget *fftBox() const { return m_fftBox; }
    QGroupBox *triggerGroup() const { return m_triggerGroup; }
    QGroupBox *acqProcessGroup() const { return m_acqBox; }
    QGroupBox *axisScaleGroup() const { return m_axisScaleBox; }
    QDoubleSpinBox *axisTimeBaseSpin() const { return m_axisHDivSpin; }
    QComboBox *axisTimeBaseUnitCombo() const { return m_axisHDivUnit; }
    QDoubleSpinBox *axisHorizOffsetSpin() const { return m_axisHPosSpin; }
    QDoubleSpinBox *axisVoltDivSpin() const { return m_axisVDivSpin; }
    QDoubleSpinBox *axisVertOffsetSpin() const { return m_axisVOffSpin; }
    QGroupBox *mathGroup() const { return m_mathGroup; }
    QGroupBox *refGroup() const { return m_refGroup; }
    QGroupBox *fftGroup() const { return m_fftGroup; }
    QGroupBox *cursorGroup() const { return m_cursorGroup; }
    QPushButton *trigModeButton(int idx) const { return (idx >= 0 && idx < 3) ? m_trigModeBtns[idx] : nullptr; }
    QPushButton *trigEdgeButton(int idx) const { return (idx >= 0 && idx < 2) ? m_trigEdgeBtns[idx] : nullptr; }
    QDoubleSpinBox *triggerLevelSpin() const { return m_levelSpin; }
    QPushButton *cursorModeButton(int idx) const { return (idx >= 0 && idx < 5) ? m_cursorModeButtons[idx] : nullptr; }

    bool scopeAll() const { return m_scopeAll; }
    void setScopeAll(bool all);
    void setScopeSummary(const QString &text);

signals:
    void requestTrigModeChanged(int mode);
    void requestTriggerPolicyChanged(bool automatic);
    void requestForceTrigger();
    void requestHalfTriggerLevel();
    void requestTrigSourceChanged(int ch);
    void requestTrigEdgeChanged(int edge);
    void requestTrigLevelChanged(double volt);
    void requestPulseWidthChanged(double minUs, double maxUs);

    void acqProcessModeChanged(AcqProcessMode mode);
    void averageCountChanged(int count);
    void resetAccumulationRequested();
    void autoRollToggled(bool enabled);
    void traceRenderModeChanged(TraceRenderMode mode);
    void persistenceChanged(int ms);
    void clearPersistenceRequested();
    void xyModeChanged(bool enabled, int chX, int chY);
    void axisTimeBaseChanged(double msPerDiv);
    void axisHorizontalOffsetChanged(double offsetMs);
    void axisResetT0Requested();
    void axisVerticalScaleChanged(double vPerDiv);
    void axisVerticalOffsetChanged(double offsetVal);

    void requestCursorMode(int mode);
    void trackChannelChanged(int ch);
    void cursorGroupSelected(int index);
    void cursorGroupAddRequested();
    void cursorGroupRemoveRequested(int index);
    void cursorSourcesChanged(int groupIdx, int srcA, int srcB, bool sameSource);
    void cursorAnchorChanged(CursorAnchor anchor);
    void cursorLinkChanged(int groupIdx, bool linked);
    void cursorPullToViewRequested();
    void cursorSnapRequested(CursorSnapTarget target);
    void cursorTrackAllVisibleChanged(bool enabled);
    void cursorReadoutCardToggled(bool visible);
    void cursorValueEdited(int groupIdx, int cursorId, bool isY, double value);
    void mathConfigChanged(const MathConfig &cfg);
    void fftConfigChanged(const FftConfig &cfg);
    void refCaptureRequested(int slot);
    void refVisibleToggled(int slot, bool visible);
    void refClearRequested(int slot);

    void requestScopeChanged(bool all);

private slots:
    void onCursorXChanged(int cursorId, double timeUs);
    void onCursorYChanged(int cursorId, double voltage);

private:
    QWidget *buildAcqDisplayPane();
    QWidget *buildMathPane();
    void buildFftControls();
    QGroupBox *buildTriggerGroup();
    QGroupBox *buildCursorGroup();

    void syncCursorMode(int mode);
    void updateCursorDelta();
    void updateCursorDelta(const CursorGroupReadout &ro);
    void populateCursorSourceCombo(QComboBox *combo, int selectedSrc);
    void updateEdgeButtons(int trigMode);
    void refreshTriggerDiagram();
    void emitMathConfig();
    void emitFftConfig();

    WaveformWidget *m_bound = nullptr;
    bool m_updating = false;
    bool m_archive = false;
    Mode m_mode = Mode::Scope;
    bool m_scopeAll = false;
    QString m_scopeSummary;

    QWidget *m_acqDisplayPane = nullptr;
    QWidget *m_mathPane = nullptr;
    QWidget *m_cursorPane = nullptr;
    QLabel *m_recordMathHint = nullptr;
    QLabel *m_recordStatus = nullptr;

    // 触发详情组
    QGroupBox *m_triggerGroup = nullptr;
    QWidget *m_trigDiagram = nullptr;
    QWidget *m_trigModeWrap = nullptr;
    QPushButton *m_trigModeBtns[3]{};
    int m_trigModeIndex = 0;
    QWidget *m_triggerInputs = nullptr;
    QPushButton *m_trigPolicyBtns[2]{};
    int m_trigPolicyIndex = 0;
    QComboBox *m_srcCombo = nullptr;
    QPushButton *m_trigEdgeBtns[2]{};
    int m_trigEdgeIndex = 0;
    QWidget *m_pulseRangeLabel = nullptr;
    QWidget *m_pulseRangeRow = nullptr;
    QDoubleSpinBox *m_pulseMinSpin = nullptr;
    QDoubleSpinBox *m_pulseMaxSpin = nullptr;
    QDoubleSpinBox *m_levelSpin = nullptr;
    QPushButton *m_halfLevelBtn = nullptr;
    QLabel *m_stateLabel = nullptr;
    QPushButton *m_forceTrigger = nullptr;
    QLabel *m_triggerHint = nullptr;
    QString m_lastTrigStatusText;
    QString m_lastTrigStatusColor;

    // 采集 / 显示
    QGroupBox *m_acqBox = nullptr;
    QComboBox *m_acqProcessCombo = nullptr;
    QWidget *m_avgCountLabel = nullptr;
    QWidget *m_avgCountRow = nullptr;
    QComboBox *m_avgCountCombo = nullptr;
    QPushButton *m_resetAccumBtn = nullptr;
    QPushButton *m_autoRollBtn = nullptr;
    QPushButton *m_renderModeBtns[3]{};
    QWidget *m_persistRowLabel = nullptr;
    QWidget *m_persistRowWidget = nullptr;
    QComboBox *m_persistCombo = nullptr;
    QPushButton *m_clearPersistBtn = nullptr;
    QPushButton *m_coordModeBtns[2]{};
    QWidget *m_xySourceLabel = nullptr;
    QWidget *m_xySourceRow = nullptr;
    QComboBox *m_xyChXCombo = nullptr;
    QComboBox *m_xyChYCombo = nullptr;

    // 水平时基 / 位移 / 共轴或焦点垂直刻度
    QGroupBox *m_axisScaleBox = nullptr;
    QDoubleSpinBox *m_axisHDivSpin = nullptr;
    QComboBox *m_axisHDivUnit = nullptr;
    QDoubleSpinBox *m_axisHPosSpin = nullptr;
    QComboBox *m_axisHPosUnit = nullptr;
    QLabel *m_axisVModeLbl = nullptr;
    QDoubleSpinBox *m_axisVDivSpin = nullptr;
    QDoubleSpinBox *m_axisVOffSpin = nullptr;
    double m_axisTimeScaleMs = 0.05;
    double m_axisHPosMs = 0.0;
    double m_axisVPerDiv = 1.0;

    // 光标 / Math / FFT / REF
    QGroupBox *m_cursorGroup = nullptr;
    QPushButton *m_cursorGroupBtns[kMaxCursorGroups]{};
    QPushButton *m_cursorAddBtn = nullptr;
    QPushButton *m_cursorRemoveBtn = nullptr;
    QPushButton *m_cursorCardBtn = nullptr;
    QPushButton *m_cursorModeButtons[5]{};
    QWidget *m_cursorCtrlRow = nullptr;
    QPushButton *m_cursorAnchorBtns[2]{};
    QPushButton *m_cursorLinkBtn = nullptr;
    QPushButton *m_cursorPullBtn = nullptr;
    QWidget *m_cursorSourceArea = nullptr;
    QLabel *m_xySourceInfoLabel = nullptr;
    QWidget *m_trackSourceRow = nullptr;
    QLabel *m_cursorSrcALabel = nullptr;
    QComboBox *m_trackChCombo = nullptr;
    QCheckBox *m_cursorSameSrcCheck = nullptr;
    QWidget *m_cursorSrcBRow = nullptr;
    QComboBox *m_cursorSrcBCombo = nullptr;
    QCheckBox *m_trackAllVisibleCheck = nullptr;
    QWidget *m_cursorSnapRow = nullptr;
    QPushButton *m_cursorSnapPeakBtn = nullptr;
    QPushButton *m_cursorSnapRiseBtn = nullptr;
    QPushButton *m_cursorSnapFallBtn = nullptr;
    QWidget *m_cursorValues = nullptr;
    QLabel *m_cursorRowLabels[2]{};
    QString m_lastCursorRowColor[2];
    QLabel *m_cursorXHeader = nullptr;
    QLabel *m_cursorYHeader = nullptr;
    QDoubleSpinBox *m_cursorX[2]{};
    QDoubleSpinBox *m_cursorY[2]{};
    QLabel *m_cursorDelta = nullptr;

    QGroupBox *m_mathGroup = nullptr;
    QWidget *m_mathBox = nullptr;
    QComboBox *m_mathOpCombo = nullptr;
    QComboBox *m_mathSrcACombo = nullptr;
    QWidget *m_mathSrcBLabel = nullptr;
    QWidget *m_mathSrcBRow = nullptr;
    QComboBox *m_mathSrcBCombo = nullptr;
    QDoubleSpinBox *m_mathScaleSpin = nullptr;
    QDoubleSpinBox *m_mathOffsetSpin = nullptr;

    QGroupBox *m_fftGroup = nullptr;
    QWidget *m_fftBox = nullptr;
    QComboBox *m_fftSrcCombo = nullptr;
    QComboBox *m_fftWindowCombo = nullptr;
    QComboBox *m_fftUnitCombo = nullptr;
    QComboBox *m_fftPointsCombo = nullptr;
    QDoubleSpinBox *m_fftStartHz = nullptr;
    QDoubleSpinBox *m_fftStopHz = nullptr;

    QGroupBox *m_refGroup = nullptr;
    struct RefRow {
        QLabel *status = nullptr;
        QPushButton *freeze = nullptr;
        QPushButton *toggleVis = nullptr;
        QPushButton *clear = nullptr;
    };
    RefRow m_refRows[2];
};

#endif // PARAMETERPANEL_H
