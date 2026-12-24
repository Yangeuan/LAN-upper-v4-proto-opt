#pragma once

#include "eye_diagram_engine.h"
#include <QFutureWatcher>
#include <QTimer>
#include <QWidget>
#include <memory>

class EyeCanvas;
class QCheckBox;
class QLabel;
class WaveformModel;
class WaveformWidget;
struct SmbReplayRecording;

class EyeDiagramDock : public QWidget {
    Q_OBJECT
public:
    explicit EyeDiagramDock(QWidget *parent = nullptr);
    void requestRefresh();
    void analyzeWindow(WaveformModel *model, WaveformWidget *plot,
                       const std::shared_ptr<const SmbReplayRecording> &record);
signals:
    void samplesRequested();
private:
    void clear();
    void display(const EyeDiagramResult &result);
    EyeDiagramConfig m_config;
    EyeCanvas *m_canvas = nullptr;
    QCheckBox *m_enabled = nullptr;
    QLabel *m_metrics = nullptr;
    QTimer m_timer;
    QFutureWatcher<EyeDiagramResult> m_watcher;
    bool m_busy = false, m_pending = false, m_discard = false;
};
