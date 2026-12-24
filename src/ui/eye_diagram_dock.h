#pragma once

#include "eye_diagram_engine.h"
#include <QFutureWatcher>
#include <QTimer>
#include <QWidget>
#include <atomic>
#include <memory>

class EyeCanvas;
class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class WaveformModel;
class WaveformWidget;
struct SmbReplayRecording;

class EyeDiagramDock : public QWidget {
    Q_OBJECT
public:
    explicit EyeDiagramDock(QWidget *parent = nullptr);
    ~EyeDiagramDock() override;
    void shutdown();
    void requestRefresh();
    void analyzeWindow(WaveformModel *model, WaveformWidget *plot,
                       const std::shared_ptr<const SmbReplayRecording> &record);
    EyeDiagramConfig config() const { return m_config; }
    void setConfig(const EyeDiagramConfig &cfg);
    const EyeDiagramResult &lastResult() const { return m_lastResult; }
    bool hasValidResult() const { return m_lastResult.error.isEmpty() && m_lastResult.totalTraces > 0; }
signals:
    void samplesRequested();
private:
    void clear();
    void cancelActiveRun();
    void display(const EyeDiagramResult &result);
    void syncControlsFromConfig();
    EyeDiagramConfig m_config;
    EyeDiagramResult m_lastResult;
    EyeCanvas *m_canvas = nullptr;
    QCheckBox *m_enabled = nullptr;
    QComboBox *m_srcBox = nullptr;
    QCheckBox *m_diffBox = nullptr;
    QComboBox *m_negBox = nullptr;
    QComboBox *m_modeBox = nullptr;
    QCheckBox *m_autoRateBox = nullptr;
    QDoubleSpinBox *m_rateSpin = nullptr;
    QComboBox *m_clkBox = nullptr;
    QComboBox *m_edgeBox = nullptr;
    QDoubleSpinBox *m_thresholdSpin = nullptr;
    QCheckBox *m_maskBox = nullptr;
    QDoubleSpinBox *m_maskWidthSpin = nullptr;
    QDoubleSpinBox *m_maskHeightSpin = nullptr;
    QLabel *m_metrics = nullptr;
    QTimer m_timer;
    QFutureWatcher<EyeDiagramResult> m_watcher;
    std::shared_ptr<std::atomic_bool> m_cancel;
    bool m_busy = false, m_pending = false, m_discard = false, m_shuttingDown = false;
};
