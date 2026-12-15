#ifndef SCOPE_QUICK_BAR_H
#define SCOPE_QUICK_BAR_H

#include "parameterpanel.h"
#include "scope_cursor.h"

#include <QColor>
#include <QDoubleSpinBox>
#include <QFrame>
#include <QHash>
#include <QList>
#include <QPair>
#include <QPointer>
#include <QWidget>

class QAbstractButton;
class QAction;
class QComboBox;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QResizeEvent;
class QShowEvent;
class QToolButton;
class TriggerFlyoutPopup;

class ScopeQuickBar : public QWidget
{
    Q_OBJECT
public:
    enum KnobKind {
        KnobVoltScale = 0,
        KnobVertOffset,
        KnobTimeScale,
        KnobHorizOffset,
        KnobTrigLevel
    };

    explicit ScopeQuickBar(QWidget *parent = nullptr);
    ~ScopeQuickBar() override = default;

    // ---- 状态回灌 ----
    void setMode(ParameterPanel::Mode mode, bool triggered = true, bool archive = false);
    void setRunning(bool running);
    void setSingleEnabled(bool enabled);
    void setSingleArmed(bool armed);
    void setTriggerReferencePercent(int percent);

    void syncVertical(int focusCh,
                      const QList<QPair<int, QPair<QString, QColor>>> &channels,
                      const QString &unit,
                      double vPerDiv,
                      double offsetVal,
                      bool perChannel);
    void syncHorizontal(double timeScaleMs,
                        double timeOffsetMs,
                        bool zoomEnabled,
                        double zoomFactor);
    void setTriggerChannelCount(int count);
    void syncTrigger(int mode, int source, int edge, double level,
                     double pulseMinUs, double pulseMaxUs, double trigChVPerDiv);
    void setTriggerConfiguration(bool locked, const QString &hint);
    void setTriggerPolicy(bool automatic, bool available);
    void setForceTriggerAvailable(bool visible, bool enabled, const QString &hint);
    void setTrigStateText(const QString &text);
    void syncCursorMode(int mode);

    // ---- 测试与内部访问器 ----
    QDoubleSpinBox *voltSpin() const { return m_voltSpin; }
    QDoubleSpinBox *vertOffsetSpin() const { return m_vOffSpin; }
    QDoubleSpinBox *timeBaseSpin() const { return m_timeBaseSpin; }
    QDoubleSpinBox *horizontalOffsetSpin() const { return m_hPosSpin; }
    QDoubleSpinBox *trigLevelSpin() const { return m_trigLevelSpin; }
    QComboBox *focusChannelCombo() const { return m_focusChCombo; }
    QPushButton *vertModeButton() const { return m_vertModeBtn; }
    QPushButton *zoomButton() const { return m_zoomBtn; }
    QPushButton *trigCapsuleButton() const { return m_trigCapsuleBtn; }
    TriggerFlyoutPopup *triggerFlyout() const { return m_trigFlyout; }
    QPushButton *cursorModeButton(int mode) const { return (mode >= 0 && mode < 5) ? m_cursorBtns[mode] : nullptr; }
    QPushButton *runButton() const { return m_runBtn; }
    QPushButton *singleButton() const { return m_singleBtn; }
    QPushButton *autoButton() const { return m_autoBtn; }
    QPushButton *fitViewButton() const { return m_fitViewBtn; }
    QPushButton *resetT0Button() const { return m_resetT0Btn; }
    QLabel *acqStatusBadge() const { return m_acqBadgeLbl; }
    QWidget *mainControlWidget() const { return m_secMain; }

    void applyWheelKnobStep(KnobKind kind, int dir, Qt::KeyboardModifiers mods);
    void setCompactVerticalMode(bool compact);
    void showTriggerFlyoutAt(const QRect &globalAnchorRect);

signals:
    void requestRunStop();
    void requestSingle();
    void requestAutoSet();
    void requestFitView();
    void requestSave();
    void requestExportCsv();
    void requestExportScreenshot();
    void requestExportTestReport();
    void requestExportRecordSelection();
    void requestSavePreset();
    void requestLoadPreset();
    void requestResetDefaults();

    void focusChannelSelected(int ch);
    void focusVerticalChanged(double vPerDiv, double offsetVal);
    void unifiedVerticalScaleChanged(double vPerDiv);
    void unifiedVerticalOffsetChanged(double offsetVal);
    void perChannelVerticalToggled(bool perChannel);

    void timeBaseChanged(double msPerDiv);
    void horizontalOffsetChanged(double offsetMs);
    void resetT0Requested();
    void zoomToggled(bool enabled);

    void requestTrigModeChanged(int mode);
    void requestTriggerPolicyChanged(bool automatic);
    void requestTrigSourceChanged(int ch);
    void requestTrigEdgeChanged(int edge);
    void requestTrigLevelChanged(double volt);
    void requestPulseWidthChanged(double minUs, double maxUs);
    void requestForceTrigger();
    void requestHalfTriggerLevel();

    void requestCursorMode(int mode);
    void cursorPullToViewRequested();
    void cursorSnapRequested(CursorSnapTarget target);
    void openFullCursorPanelRequested();

    void acqBadgeChanged(const QString &text, const QString &fgHex,
                         const QString &bgHex, const QString &bdHex);
    void compactHeightChanged(int height);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;

private:
    QFrame *makeSectionCard(const QString &title, QWidget *&bodyOut,
                            const QString &accentHex = QString(),
                            const QString &bgHex = QString(),
                            const QString &borderHex = QString(),
                            const QString &textHex = QString());
    QPushButton *makeStepButton(const QString &text, const QString &objName, QWidget *parent);
    void applyCompactHeight(int h);
    void refreshCompactHeight();
    void updateRunButtonVisual();
    void updateAcqBadgeVisual();
    void updateTrigCapsuleSummary();
    void showTriggerFlyout();
    void installSpinEditBehavior(QDoubleSpinBox *spin);
    bool isSpinEditing(const QDoubleSpinBox *spin) const;
    void syncSpinValueSafely(QDoubleSpinBox *spin, double value, const QString &suffix = QString());
    static double stepOneTwoFive(double current, int steps, double minVal, double maxVal);

    QPointer<QLineEdit> m_selectAllOnRelease;
    QHash<const QDoubleSpinBox *, double> m_lastSyncedSpinVal;
    QList<QPair<int, QPair<QString, QColor>>> m_lastFocusChannels;

    bool m_updating = false;
    bool m_running = false;
    bool m_singleArmed = false;
    bool m_archive = false;
    bool m_perChannel = true;
    bool m_compactVertical = true;
    int m_trigRefPercent = 50;
    ParameterPanel::Mode m_mode = ParameterPanel::Mode::Scope;

    double m_trigChVPerDiv = 1.0;
    int m_trigModeIndex = 0;
    int m_trigSourceIndex = 0;
    int m_trigEdgeIndex = 0;
    QString m_rawTrigStateText;
    QString m_trigStateColor = QStringLiteral("#7C8FA6");
    QString m_lastBadgeKey;
    QString m_lastTrigCapsuleColor;

    // 1. 主控
    QFrame *m_secMain = nullptr;
    QLabel *m_acqBadgeLbl = nullptr;
    QPushButton *m_runBtn = nullptr;
    QPushButton *m_singleBtn = nullptr;
    QPushButton *m_fitViewBtn = nullptr;
    QPushButton *m_autoBtn = nullptr;
    QPushButton *m_quickShotBtn = nullptr;
    QToolButton *m_exportBtn = nullptr;
    QAction *m_exportRecordSelAct = nullptr;
    QAction *m_presetSepAct = nullptr;
    QList<QAction *> m_presetActions;

    // 2. 垂直
    QFrame *m_secVert = nullptr;
    QComboBox *m_focusChCombo = nullptr;
    QDoubleSpinBox *m_voltSpin = nullptr;
    QDoubleSpinBox *m_vOffSpin = nullptr;
    QPushButton *m_vOffZeroBtn = nullptr;
    QPushButton *m_vertModeBtn = nullptr;

    // 3. 水平
    QFrame *m_secHoriz = nullptr;
    QDoubleSpinBox *m_timeBaseSpin = nullptr;
    QDoubleSpinBox *m_hPosSpin = nullptr;
    QPushButton *m_resetT0Btn = nullptr;
    QPushButton *m_zoomBtn = nullptr;

    // 4. 触发
    QFrame *m_secTrig = nullptr;
    QPushButton *m_trigCapsuleBtn = nullptr;
    QDoubleSpinBox *m_trigLevelSpin = nullptr;
    QPushButton *m_halfLevelBtn = nullptr;
    TriggerFlyoutPopup *m_trigFlyout = nullptr;

    // 5. 光标
    QFrame *m_secCursor = nullptr;
    QPushButton *m_cursorBtns[5]{};
    QPushButton *m_cursorPullBtn = nullptr;
    QToolButton *m_cursorSnapBtn = nullptr;
};

class TriggerFlyoutPopup : public QFrame
{
    Q_OBJECT
public:
    explicit TriggerFlyoutPopup(QWidget *parent = nullptr);

    void setTriggerChannelCount(int count);
    void syncTriggerUi(int mode, int source, int edge, double pulseMinUs, double pulseMaxUs);
    void setTriggerConfiguration(bool locked, const QString &hint);
    void setTriggerPolicy(bool automatic, bool available);
    void setForceTriggerAvailable(bool visible, bool enabled, const QString &hint);
    void setTrigStateText(const QString &statusText, const QString &colorHex);

    QPushButton *modeButton(int idx) const { return (idx >= 0 && idx < 3) ? m_modeBtns[idx] : nullptr; }
    QPushButton *policyButton(int idx) const { return (idx >= 0 && idx < 2) ? m_policyBtns[idx] : nullptr; }
    QComboBox *sourceCombo() const { return m_srcCombo; }
    QPushButton *edgeButton(int idx) const { return (idx >= 0 && idx < 2) ? m_edgeBtns[idx] : nullptr; }
    QPushButton *forceButton() const { return m_forceBtn; }

signals:
    void requestTrigModeChanged(int mode);
    void requestTriggerPolicyChanged(bool automatic);
    void requestTrigSourceChanged(int ch);
    void requestTrigEdgeChanged(int edge);
    void requestPulseWidthChanged(double minUs, double maxUs);
    void requestForceTrigger();

private:
    void updateEdgeLabels(int trigMode);

    bool m_updating = false;
    QWidget *m_modeWrap = nullptr;
    QPushButton *m_modeBtns[3]{};
    QWidget *m_inputsWrap = nullptr;
    QPushButton *m_policyBtns[2]{};
    QComboBox *m_srcCombo = nullptr;
    QPushButton *m_edgeBtns[2]{};
    QWidget *m_pulseRow = nullptr;
    QWidget *m_pulseLabel = nullptr;
    QDoubleSpinBox *m_pulseMinSpin = nullptr;
    QDoubleSpinBox *m_pulseMaxSpin = nullptr;
    QLabel *m_stateLabel = nullptr;
    QString m_lastFlyoutStateColor;
    QPushButton *m_forceBtn = nullptr;
    QLabel *m_hintLabel = nullptr;
};

// 点击绘图区顶部 H / V 共轴胶囊弹出的精准数值刻度与位移浮层
class AxisScaleFlyoutPopup : public QFrame
{
    Q_OBJECT
public:
    explicit AxisScaleFlyoutPopup(QWidget *parent = nullptr);

    void syncValues(double timeScaleMs, double hPosMs,
                    double vPerDiv, double vOffsetVal,
                    bool perChannel,
                    const QString &vertTargetLabel,
                    const QString &vertUnit);
    void focusField(bool focusVertical);

    QDoubleSpinBox *timeBaseSpin() const { return m_hDivSpin; }
    QComboBox *timeBaseUnitCombo() const { return m_hDivUnit; }
    QDoubleSpinBox *horizontalOffsetSpin() const { return m_hPosSpin; }
    QComboBox *horizontalOffsetUnitCombo() const { return m_hPosUnit; }
    QDoubleSpinBox *voltDivSpin() const { return m_vDivSpin; }
    QDoubleSpinBox *vertOffsetSpin() const { return m_vOffSpin; }
    QLabel *verticalSectionLabel() const { return m_vertSectionLbl; }

    static double stepOneTwoFive(double current, int steps, double minVal, double maxVal);
    static void splitTimeMs(double ms, double &outVal, int &outUnitIdx, int fallbackUnitIdx = 2);
    static double unitMultiplierMs(int unitIdx);

signals:
    void timeBaseChanged(double msPerDiv);
    void horizontalOffsetChanged(double offsetMs);
    void resetT0Requested();
    void verticalScaleChanged(double vPerDiv);
    void verticalOffsetChanged(double offsetVal);

private:
    void emitTimeBaseFromUi();
    void emitHorizontalOffsetFromUi();

    bool m_updating = false;
    bool m_perChannel = true;
    double m_timeScaleMs = 0.05;
    double m_hPosMs = 0.0;
    double m_vPerDiv = 1.0;
    double m_vOffVal = 0.0;
    QString m_vertUnit = QStringLiteral("V");

    QLabel *m_modeBadge = nullptr;
    QDoubleSpinBox *m_hDivSpin = nullptr;
    QComboBox *m_hDivUnit = nullptr;
    QDoubleSpinBox *m_hPosSpin = nullptr;
    QComboBox *m_hPosUnit = nullptr;
    QLabel *m_vertSectionLbl = nullptr;
    QDoubleSpinBox *m_vDivSpin = nullptr;
    QDoubleSpinBox *m_vOffSpin = nullptr;
};

#endif // SCOPE_QUICK_BAR_H
