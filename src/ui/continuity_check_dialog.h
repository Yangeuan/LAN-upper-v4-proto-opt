#ifndef CONTINUITY_CHECK_DIALOG_H
#define CONTINUITY_CHECK_DIALOG_H

#include "scope_dsp.h"
#include "smb_record_reader.h"

#include <QDialog>
#include <QFutureWatcher>
#include <QVector>
#include <atomic>
#include <memory>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFrame;
class QLabel;
class QProgressBar;
class QPushButton;
class QTableWidget;

struct ContinuityCheckContext {
    bool isSmbRecord = false;
    std::shared_ptr<const SmbReplayRecording> smbRecord;
    quint64 smbViewFirstPoint = 0;
    quint64 smbViewEndPoint = 0;
    quint32 smbVisibleMask = 0;
    QVector<double> smbProbeFactors;
    QVector<bool> smbInvertedFlags;
    QVector<QString> smbChannelNames;
    QVector<QString> smbUnits;

    // 内存波形（实时采集或离线文件回放）
    QString sourceTitle;
    double sampleRateHz = 0.0;
    bool hasAbsoluteTime = false;
    qint64 baseUtcEpochNs = -1;
    struct MemoryChannel {
        int channel = 0;
        QString name;
        QString unit = QStringLiteral("V");
        double rangeV = 0.0;
        quint64 baseSampleIndex = 0;
        double timeBaseOffsetMs = 0.0;
        QVector<double> samples;
        QVector<qint16> rawSamples;
        ChannelConditionParams condParams;

        int sampleCount() const
        {
            return !samples.isEmpty() ? samples.size() : rawSamples.size();
        }
    };
    QVector<MemoryChannel> memoryChannels;
};

class ContinuityCheckDialog : public QDialog
{
    Q_OBJECT
public:
    explicit ContinuityCheckDialog(QWidget *parent = nullptr);
    ~ContinuityCheckDialog() override;

    void setContext(const ContinuityCheckContext &ctx, bool autoStart = false);
    void startCheck();
    void cancelCheck();
    bool isRunning() const { return m_running; }
    const ContinuityReport &lastReport() const { return m_report; }
    bool exportReportCsv(const QString &filePath, QString *errOut = nullptr) const;
    void refreshDisplayTimeZone();

    // 自动化验证辅助访问器
    QComboBox *scopeCombo() const { return m_scopeCombo; }
    QComboBox *channelCombo() const { return m_channelCombo; }
    QComboBox *sensitivityCombo() const { return m_sensitivityCombo; }
    QTableWidget *eventsTable() const { return m_table; }
    QLabel *statusHeadlineLabel() const { return m_headlineLbl; }
    QLabel *summaryDetailLabel() const { return m_detailLbl; }
    QPushButton *startButton() const { return m_startBtn; }
    QPushButton *jumpButton() const { return m_jumpBtn; }
    QPushButton *exportButton() const { return m_exportBtn; }

signals:
    void jumpToEventRequested(const ContinuityEvent &ev, bool isSmbRecord, double recommendedWindowMs);
    void checkFinished(const ContinuityReport &report);

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onStartClicked();
    void onCancelClicked();
    void onExportClicked();
    void onJumpSelected();
    void onSensitivityChanged(int index);
    void onWorkerProgress(int percent, quint64 donePts, quint64 totalPts);
    void onWorkerFinished();

private:
    void setupUi();
    void populateControlsFromContext();
    void renderReport(const ContinuityReport &report);
    void updateActionStates();
    ContinuityCheckOptions currentOptions() const;
    QString formatEventTime(const ContinuityEvent &ev) const;
    double recommendedWindowMsForEvent(const ContinuityEvent &ev) const;

    ContinuityCheckContext m_ctx;
    ContinuityReport m_report;
    bool m_running = false;
    std::shared_ptr<std::atomic_bool> m_cancelFlag;
    QFutureWatcher<ContinuityReport> m_watcher;

    QLabel *m_sourceLbl = nullptr;
    QComboBox *m_scopeCombo = nullptr;
    QComboBox *m_channelCombo = nullptr;
    QComboBox *m_sensitivityCombo = nullptr;
    QLabel *m_customStepLbl = nullptr;
    QDoubleSpinBox *m_customStepSpin = nullptr;
    QCheckBox *m_slopeCheck = nullptr;
    QCheckBox *m_flatlineCheck = nullptr;
    QPushButton *m_startBtn = nullptr;
    QPushButton *m_cancelBtn = nullptr;
    QPushButton *m_exportBtn = nullptr;
    QPushButton *m_jumpBtn = nullptr;

    QProgressBar *m_progressBar = nullptr;
    QFrame *m_summaryCard = nullptr;
    QLabel *m_headlineLbl = nullptr;
    QLabel *m_detailLbl = nullptr;
    QLabel *m_warningLbl = nullptr;
    QTableWidget *m_table = nullptr;
    QLabel *m_footerLbl = nullptr;
};

#endif // CONTINUITY_CHECK_DIALOG_H
