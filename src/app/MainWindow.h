#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include "acquisition_controller.h"
#include "connection_settings_dialog.h"
#include "plotarea.h"
#include "scope_device_backend.h"
#include "scope_dsp.h"
#include "serial_decoder.h"
#include "spi_decoder.h"
#include "tcp_comm_manager.h"
#include "waveformmodel.h"

#include <QByteArray>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QJsonObject>
#include <QLabel>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QSet>
#include <QTimer>
#include <QToolButton>
#include <QtGlobal>

class QAction;
class QActionGroup;
class QApplication;
class QCloseEvent;
class QDockWidget;
class QDragEnterEvent;
class QDropEvent;
class QFrame;
class QMenu;
class QStackedWidget;
class QTreeWidget;
class QHBoxLayout;
class QVBoxLayout;
class ChannelSidebarWidget;
class ContinuityCheckDialog;
struct ContinuityCheckContext;
class DeviceStorageController;
class DockTitleBar;
class FftPanel;
class EyeDiagramDock;
class AxisScaleFlyoutPopup;
class AddChannelQuickPopup;
class ChannelQuickPopup;
class MeasurePanel;
class ParameterPanel;
class ProtocolDecodeController;
class ProtocolDecodeController;
class ProtocolDockWidget;
class ProtocolErrorMonitor;
class ProtocolPanel;
class RecordReplayPanel;
class ReplayTimelineBar;
class ScopeQuickBar;
class UnifiedDeviceBackend;
class WaveformWidget;

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    QLabel *timeSyncStatusLabel() const { return m_timeSyncLabel; }
    QToolButton *timeZoneButton() const { return m_timeZoneBtn; }
    void setDisplayTimeZone(const QString &tzId);
    QFrame *liveRecordingBanner() const { return m_liveRecBanner; }
    ReplayTimelineBar *replayTimelineBar() const { return m_replayTimelineBar; }
    void triggerTimeSyncNow();
    void exportTdms();
    enum class WorkspacePreset {
        DefaultScope = 0,
        SpectrumPower,
        ProtocolDebug,
        PrecisionMeasure,
        TriggerCapture,
        FullAnalysis,
        ZenFullPlot,
        DualScreenFloat
    };

    enum class Edition {
        Network = 0,
        LocalPcie
    };

    explicit MainWindow(QWidget *parent = nullptr, Edition edition = Edition::Network,
                        ScopeDeviceBackend *injectedBackend = nullptr);
    ~MainWindow() override;
    static void applyIndustrialTheme(QApplication &app);

    // 公开检查与自动化验证接口
    Edition edition() const { return m_edition; }
    bool isLocalEdition() const { return m_edition == Edition::LocalPcie || (m_comm && m_comm->isLocalBackend()); }
    bool supportsAccessModeSwitch() const { return m_unifiedBackend != nullptr; }
    bool switchDeviceAccessMode(bool localPcie);
    WaveformModel *model() const { return m_model; }
    ScopeDeviceBackend *deviceBackend() const { return m_comm; }
    TcpCommManager *commManager() const;
    AcquisitionController *acquisitionController() const { return m_acqController; }
    PlotArea *livePlotArea() const { return m_plotArea; }
    ParameterPanel *liveParamPanel() const { return m_paramPanel; }
    ChannelSidebarWidget *channelSidebar() const { return m_channelSidebar; }
    MeasurePanel *liveMeasurePanel() const { return m_measurePanel; }
    ProtocolPanel *liveProtocolPanel() const { return m_protocolPanel; }
    ProtocolPanel *replayProtocolPanel() const { return m_replayProtocolPanel; }
    ProtocolDecodeController *protocolController() const { return m_protocolController; }
    ProtocolErrorMonitor *protocolErrorMonitor() const { return m_errorMonitor; }
    DeviceStorageController *storageController() const { return m_storageController; }
    FftPanel *liveFftPanel() const { return m_fftPanel; }
    RecordReplayPanel *recordReplayPanel() const { return m_recordPanel; }
    WaveformModel *replayModel() const { return m_replayModel; }
    PlotArea *replayPlotArea() const { return m_replayPlotArea; }
    QToolButton *storageStatusButton() const;
    QAction *protocolAction() const { return m_protocolAct; }
    QAction *continuityCheckAction() const { return m_continuityCheckAct; }
    QAction *restartLowerServiceAction() const { return m_restartServiceAct; }
    QAction *forceRebootLowerHostAction() const { return m_forceRebootAct; }
    int telemetryPollIntervalMs() const { return m_telemetryPollTimer.interval(); }
    void requestHostControl(uint8_t action, bool skipConfirm = false);
    ContinuityCheckDialog *continuityCheckDialog() const;
    void openContinuityCheckDialog();
    ContinuityCheckContext buildContinuityCheckContext() const;
    const SerialDecoderConfig &serialConfig() const;
    const SpiDecoderConfig &spiConfig() const;
    ProtocolBusKind activeDecodeBus() const;
    void selectSpiDecodeMode();
    QPushButton *connectionSettingsButton() const { return m_connSettingsBtn; }
    ConnectionSettingsDialog *activeConnectionDialog() const;
    const QVector<SmbShareEntry> &remoteShares() const;
    QPushButton *archiveToggleButton() const { return m_archiveBtn; }
    QComboBox *sampleRateCombo() const { return m_sampleRateCombo; }
    QComboBox *memDepthCombo() const { return m_memDepthCombo; }
    QComboBox *trigPosCombo() const { return m_trigPosCombo; }
    QPushButton *scopeModeButton() const { return m_scopeModeButton; }
    QPushButton *recordingModeButton() const { return m_recordingModeButton; }
    QPushButton *replayModeButton() const { return m_replayModeButton; }
    QPushButton *board6522Button() const { return m_board6522Btn; }
    QPushButton *board7104Button() const { return m_board7104Btn; }
    QPushButton *saveOfflineDefaultButton() const { return m_saveDefaultBtn; }
    QLabel *standaloneStatusBadge() const { return m_standaloneBadge; }
    bool isStandaloneRecordingActive() const { return m_remoteStandaloneActive; }
    ParameterPanel *replayParamPanel() const { return m_replayParamPanel; }
    MeasurePanel *replayMeasurePanel() const { return m_replayMeasurePanel; }
    FftPanel *replayFftPanel() const { return m_replayFftPanel; }
    QAction *replayBackAction() const { return m_replayBackAct; }
    QString screenshotWatermarkText() const;
    bool isRunning() const { return m_running; }
    bool hasBoardCaps() const { return m_hasBoardCaps; }
    const board_caps_t &boardCaps() const { return m_boardCaps; }
    uint16_t connectedBoardId() const { return m_hasBoardCaps ? m_boardCaps.board_id : FRAME_BOARD_ID_WD6522; }
    double selectedSampleRateHz() const;

    // V4 工作台窗口与快捷控制访问器
    ScopeQuickBar *quickBar() const { return m_quickBar; }
    AxisScaleFlyoutPopup *axisScaleFlyout() const { return m_axisScaleFlyout; }
    ProtocolDockWidget *protocolDockWidget() const { return m_protocolDockWidget; }
    QDockWidget *generalDock() const { return m_generalDock; }
    QDockWidget *channelsDock() const { return m_channelsDock; }
    QDockWidget *acqDisplayDock() const { return m_acqDispDock; }
    QDockWidget *mathDock() const { return m_mathDock; }
    QDockWidget *eyeDock() const { return m_eyeDock; }
    QDockWidget *fftDock() const { return m_fftDock; }
    QDockWidget *cursorDock() const { return m_cursorDock; }
    QDockWidget *measureDock() const { return m_measureDock; }
    QDockWidget *protocolDock() const { return m_protocolDock; }
    DockTitleBar *dockTitleBar(QDockWidget *dock) const;
    QMenu *viewMenu() const { return m_viewMenu; }
    QMenu *layoutMenu() const { return m_layoutMenu; }
    QPushButton *topParamsCollapseButton() const { return m_paramsCollapseBtn; }
    QPushButton *topConsoleCollapseButton() const { return m_consoleCollapseBtn; }
    QPushButton *topConsoleFloatButton() const { return m_consoleFloatBtn; }
    bool isTopParamsCollapsed() const { return m_paramsCollapsed; }

    void setTopParamsCollapsed(bool collapsed);
    void toggleTopConsoleFloating();
    void applyWorkspacePreset(WorkspacePreset preset);
    void toggleZenMode();
    void resetDockLayout();

    bool openReplayFile(const QString &filePath, QString *errOut = nullptr);
    bool openDroppedOrCliPath(const QString &filePath, QString *errOut = nullptr);
    bool openStoredRecordAt(const QString &root, quint32 round = 0, bool autoOpenSingle = false, QString *errOut = nullptr);
    bool exportTdmsToFile(const QString &filePath, QString *errOut = nullptr);
    bool exportCsvToFile(const QString &filePath, quint64 firstPoint = 0, quint64 endPoint = 0,
                         bool hasRange = false, QString *errOut = nullptr);
    bool exportHtmlReportToFile(const QString &filePath, QString *errOut = nullptr);
    QImage renderWaveformScreenshot() const;
    bool savePresetToFile(const QString &filePath, QString *errOut = nullptr) const;
    bool loadPresetFromFile(const QString &filePath, QString *errOut = nullptr);
    void resetToDefaultConfig();

public slots:
    void exportTestReport();
    void dockAllFloatingWindows();

protected:
    void closeEvent(QCloseEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private slots:
    void startStop();
    void singleShot();
    void autoSet();
    void save();
    void exportCsv();
    void exportScreenshot();
    void savePreset();
    void loadPreset();
    void fitReplayView();
    void enterReplayBrowserMode();
    void openReplay();
    void openStoredRecord();
    void openHttpRecord();
    void openLocalRecordDirectory();
    void onUploadArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints, uint16_t pointCount);
    void onAcquisitionFinished(bool finite, bool complete, const QString &message);
    void onModelChanged();
    void updateMeasurements();
    void showChannelPanel(bool visible);
    void setCursorMode(int mode);
    void onScopeChanged(bool all);
    void onWidgetCursorDragged(WaveformWidget *src, int cursorId, double ratioX, double ratioY);
    void onRefreshTimer();
    void syncRefreshTimerState();
    void onConnectionStateChanged(ScopeDeviceBackend::ConnState state);
    void onConnectBtnClicked();
    void tryAutoConnect();

private:
    struct Measurement {
        ScopeMeasureResult result;
        QString tip;
    };
    struct MeasureBatchResult {
        QVector<Measurement> rows;
        bool hasDual = false;
        DualMeasureResult dual;
    };
    struct AutoSetWorkerResult {
        quint64 generation = 0;
        QPointer<WaveformWidget> widget;
        QPointer<WaveformModel> model;
        QPointer<ParameterPanel> panel;
        bool allowProbe = true;
        bool isSmbReplay = false;
        double recordRate = 0.0;
        double recordDurMs = 0.0;
        QList<int> channels;
        int focusCh = 0;
        QVector<AutosetAnalysis> analyses;
        QVector<double> chRates;
    };

    static QList<int> displayedChannelsForPlot(const WaveformModel *model, const WaveformWidget *plot);
    static double sampleRateForIndex(int index);
    uint8_t rangeVppToCode(double vpp) const;
    void populateSampleRateComboFromCaps(const board_caps_t &caps);
    void resetSampleRateComboToDefault();
    void populateMemDepthComboForMaxUnits(quint32 maxUnits);
    void resetMemDepthComboToDefault();
    void resetBoardCapsToDefault();
    void updateTelemetryPollInterval();

    Measurement measureSamplesForChannel(int ch, WaveformModel *model) const;
    QVector<QVector<qint16>> measurementSamples(int ch, WaveformModel *model) const;
    QVector<double> measurementPhysicalSamples(int ch, WaveformModel *model, double *outRate) const;
    bool isCursorDrivenMeasureMode() const;
    void enableTimeCursorForMeasurement();

    void setupUi();
    void setupMenus();
    void addCursorMenu(QMenu *parent);
    void syncAnalysisDocks();
    void syncQuickCursorMode();
    enum class DecodeBus { Serial, Arinc429, Mil1553, Spi, Can, I2c };
    void addProtocolMenu(QMenu *parent);
    void selectDecodeBus(DecodeBus bus, const QString &label);
    void arrangeWorkspaceDocks();
    void setupToolbar();
    QDockWidget *createDock(const QString &objectName, const QString &title,
                            Qt::DockWidgetArea area, QWidget *content,
                            DockTitleBar *&titleBarOut, bool defaultVisible);
    void changeSplitMode(PlotArea::Mode mode);
    void setupScreenChannelMenu();
    void enterReplayMode(const QString &filePath);
    bool enterTdmsReplayMode(const QString &filePath, QString *errOut = nullptr);
    bool enterCsvReplayMode(const QString &filePath, QString *errOut = nullptr);
    bool enterRawReplayMode(const QString &filePath, QString *errOut = nullptr);
    bool enterSegmentReplayMode(const QString &filePath, QString *errOut = nullptr);
    WaveformWidget *activePlot() const;
    void appendLog(const QString &msg);
    PlotArea *currentPlotArea() const;
    ParameterPanel *currentParamPanel() const;
    WaveformModel *currentModel() const;
    MeasurePanel *currentMeasurePanel() const;
    ProtocolPanel *currentProtocolPanel() const;
    FftPanel *currentFftPanel() const;
    void scheduleSerialDecode();
    bool isScopeAll() const;
    double activeTimeScaleMs() const;
    void refreshScopeSummary();
    void refreshFocusVerticalUi();
    void syncReplayChannelAliasesFromActiveRecord();
    void persistChannelNamesForSmbRecord(quint64 recordId, const QString &directory, bool retryInBackground);
    void applyChannelLabelMode(WaveformWidget::ChannelLabelMode mode, bool saveSettings = true);
    void applyTimeBaseMs(double ms);
    void applyHorizontalOffsetMs(double offsetMs);
    void applyActiveVerticalScale(double vdiv, bool forceUnified = false);
    void applyActiveVerticalOffset(double off, bool forceUnified = false);
    void syncAxisScaleControls();
    void showAxisScaleFlyout(WaveformWidget *plot, bool focusVertical);
    void refreshQuickBarHorizontalUi();
    void refreshQuickBarTriggerUi();
    void broadcastWidgetState(WaveformWidget *src);
    void autoSetOne(WaveformWidget *w, WaveformModel *model, ParameterPanel *panel, bool allowProbe = true);
    void applyAutoSetWorkerResult();
    void cancelAutoSetProbe();
    void completeAutoSetProbe();
    bool tryStepUpHardwareRangeForClip(int ch);
    void applyHalfTriggerLevel();
    void resetT0ToCenter();
    void sendChannelConfig(int ch, int rangeCode, bool enable);
    bool prepareAcquisitionConfig(bool finite, bool repeat, AcquisitionController::DataMode mode,
                                  ch_cfg_t &channels, module_cfg_t &module, uint32_t &uploadMask,
                                  AcqExtConfig &ext, bool force);
    quint32 deviceMaxCaptureUnits() const;
    int maximumCaptureUnits(quint32 visibleMask) const;
    int maximumPretriggerUnits(int maxCaptureUnits) const;
    int selectedScopeMemDepthUnits() const;
    int scopeRepeatCapUnits() const;
    int selectedScopeTrigPosPercent() const;
    void syncTriggerReferenceToPlots(bool snapViewport);
    bool activeHardwareCoversScopeView(int &outLen, int &outOff) const;
    void updateConnectionUI(ScopeDeviceBackend::ConnState state);
    void fillMeasureTable();
    void updateAcquisitionControls();
    void updateTriggerControls();
    void setRecordingMode(bool recording);
    bool triggeredAcquisition() const;
    bool archiveEnabled() const;
    bool canLiveReconfigure() const;
    void scheduleLiveReconfigure(int delayMs = 350);
    void applyLiveReconfigure();
    void restartFiniteWithCurrentConfig(bool force);
    QString effectiveTrigStateText() const;
    void startTriggerWaitHoldoff();
    void markTriggerActive(const QString &stateText);
    void showStatusBarWarning(const QString &message, int holdMs = 3000);
    void startAcquisition(bool finite, bool repeat, bool force = false);
    void forceTrigger();
    void updateCaptureTiming();
    void onNetworkSettingsClicked();
    void pickLocalStorageDirectory();
    void syncAccessModeUi();
    void refreshRemoteShares(const QString &hostOverride = {});
    void applyConnectionAndShareSettings(const QString &address, quint16 port,
                                         const QString &sharePath, bool forceConnect);
    bool sharePathMatchesHost(const QString &sharePath, const QString &host) const;
    void syncRefButtonsUi();
    QString effectiveShareRoot() const;
    void refreshDeviceStorageInfo(bool userInitiated = false);
    void showDeviceStorageDialog();
    void updateStorageUi();
    void requestBoardSwitch(uint16_t boardId);
    void saveDeviceDefaultPreset();
    void advanceSaveDefaultStep();
    void finishSaveDefault(bool ok, const QString &message);
    void applyActiveCfgResponse(const active_cfg_resp_t &cfg);
    void handleRecordStats(const record_stats_t &stats);
    void setupLiveRecordingBanner(QVBoxLayout *liveLayout);
    void resetLiveRecordingBanner(bool showInitial, double nominalMBps, quint64 roundPointsPerCh, int chCount);
    void updateLiveRecordingBannerForTriggerRound(quint64 recordId, quint32 round);
    void refreshLiveRecordingBannerTick();
    void hideLiveRecordingBanner(bool keepOverflowSummary = false);
    void syncReplayTimelineForFileMode();
    void jumpToContinuityEvent(const ContinuityEvent &ev, bool isSmbRecord, double recommendedWindowMs);
    void updateBoardControls();
    void cacheBoardLocalUiState(uint16_t boardId);
    void restoreBoardLocalUiState(uint16_t boardId);

    QJsonObject exportStateToJson() const;
    void applyStateFromJson(const QJsonObject &obj);
    void saveStateToSettings() const;
    void loadStateFromSettings();
    void setupTopConsoleCornerBar();
    void syncTopConsoleGeometry();
    void syncTopConsoleCornerUi();

    Edition m_edition = Edition::Network;
    WaveformModel *m_model = nullptr;
    WaveformModel *m_replayModel = nullptr;
    bool m_replayFileTriggerValid = false;
    WaveFileTrigger m_replayFileTrigger{};
    ScopeDeviceBackend *m_comm = nullptr;
    UnifiedDeviceBackend *m_unifiedBackend = nullptr;
    QAction *m_modeNetworkAct = nullptr;
    QAction *m_modeLocalAct = nullptr;
    QAction *m_timeSyncMenuAct = nullptr;
    QAction *m_netSettingMenuAct = nullptr;
    QAction *m_localDirMenuAct = nullptr;
    QAction *m_rescanLocalMenuAct = nullptr;
    QAction *m_storageMenuAct = nullptr;
    QAction *m_resumeReadMenuAct = nullptr;
    AcquisitionController *m_acqController = nullptr;
    ProtocolDecodeController *m_protocolController = nullptr;
    ProtocolErrorMonitor *m_errorMonitor = nullptr;
    DeviceStorageController *m_storageController = nullptr;
    ChannelQuickPopup *m_channelQuickPopup = nullptr;
    AddChannelQuickPopup *m_addChannelQuickPopup = nullptr;
    QAction *m_maskEnableAct = nullptr;
    QAction *m_maskStopOnFailAct = nullptr;

    QStackedWidget *m_stack = nullptr;
    QWidget *m_livePage = nullptr;
    QWidget *m_replayPage = nullptr;
    QWidget *m_liveCaptureBox = nullptr;
    QWidget *m_replayCaptureBox = nullptr;
    PlotArea *m_plotArea = nullptr;
    PlotArea *m_replayPlotArea = nullptr;
    ReplayTimelineBar *m_replayTimelineBar = nullptr;

    // 实时存储模式大号速率状态条（位于实时画布正上方，非录盘时自动隐藏）
    QFrame *m_liveRecBanner = nullptr;
    QLabel *m_liveRecStateLbl = nullptr;
    QLabel *m_liveRecRateLbl = nullptr;
    QLabel *m_liveRecDetailLbl = nullptr;
    QLabel *m_liveRecFifoLbl = nullptr;
    QLabel *m_liveRecTagLbl = nullptr;
    QPushButton *m_liveRecDismissBtn = nullptr;
    QTimer m_liveRecTickTimer;
    QElapsedTimer m_recStartClock;
    double m_recNominalMBps = 0.0;
    quint64 m_recRoundPointsPerCh = 0;
    int m_recActiveChCount = 0;
    quint32 m_recTriggerRounds = 0;
    quint32 m_recEdgeRounds = 0;
    quint32 m_recAutoRounds = 0;
    quint32 m_recForceRounds = 0;
    quint8 m_recLastTriggerEvent = 0;
    bool m_recStatsArrived = false;
    int m_liveRecBannerStyleMode = -1;
    int m_liveRecRateStyleMode = -1;
    int m_liveRecFifoStyleMode = -1;

    // 工作台停靠窗与实时/回放内容栈
    QDockWidget *m_generalDock = nullptr;
    QDockWidget *m_channelsDock = nullptr;
    QDockWidget *m_measureDock = nullptr;
    QDockWidget *m_acqDispDock = nullptr;
    QDockWidget *m_mathDock = nullptr;
    EyeDiagramDock *m_eyePanel = nullptr;
    QDockWidget *m_eyeDock = nullptr;
    DockTitleBar *m_eyeDockTitle = nullptr;
    QDockWidget *m_fftDock = nullptr;
    QDockWidget *m_cursorDock = nullptr;
    QDockWidget *m_protocolDock = nullptr;

    DockTitleBar *m_generalDockTitle = nullptr;
    DockTitleBar *m_channelsDockTitle = nullptr;
    DockTitleBar *m_measureDockTitle = nullptr;
    DockTitleBar *m_acqDispDockTitle = nullptr;
    DockTitleBar *m_mathDockTitle = nullptr;
    DockTitleBar *m_fftDockTitle = nullptr;
    DockTitleBar *m_cursorDockTitle = nullptr;
    DockTitleBar *m_protocolDockTitle = nullptr;

    QStackedWidget *m_channelsDockStack = nullptr;
    QStackedWidget *m_measureDockStack = nullptr;
    QStackedWidget *m_acqDispDockStack = nullptr;

    ScopeQuickBar *m_quickBar = nullptr;
    AxisScaleFlyoutPopup *m_axisScaleFlyout = nullptr;
    QPointer<QMenuBar> m_inlineMenuBar;
    QPointer<QWidget> m_topConsoleBox;
    QPointer<QWidget> m_modeHeader;
    QPointer<QWidget> m_sessionStrip;
    QPointer<QWidget> m_paramsCollapseBox;
    QPointer<QWidget> m_topCornerWrap;
    QPointer<QLabel> m_cornerStatusLbl;
    QPointer<QPushButton> m_paramsCollapseBtn;
    QPointer<QPushButton> m_consoleCollapseBtn;
    QPointer<QPushButton> m_consoleFloatBtn;
    QPointer<QToolButton> m_fullscreenBtn;
    QPointer<QPushButton> m_vertStackedBtn;
    QPointer<QPushButton> m_vertCoaxBtn;
    QPointer<QPushButton> m_sessionZoomBtn;
    QPointer<QPushButton> m_liveT0Btn;
    WaveformWidget::ChannelLabelMode m_channelLabelMode = WaveformWidget::ChannelLabelBoth;
    bool m_paramsCollapsed = false;
    QStackedWidget *m_mathDockStack = nullptr;
    QStackedWidget *m_fftDockStack = nullptr;
    QStackedWidget *m_cursorDockStack = nullptr;
    ProtocolDockWidget *m_protocolDockWidget = nullptr;

    ChannelSidebarWidget *m_channelSidebar = nullptr;
    QTreeWidget *m_chTree = nullptr;
    QWidget *m_fileReplayPane = nullptr;
    QLabel *m_fileReplayInfoLabel = nullptr;
    QTreeWidget *m_replayTree = nullptr;
    QStackedWidget *m_replayBrowser = nullptr;
    RecordReplayPanel *m_recordPanel = nullptr;
    FftPanel *m_fftPanel = nullptr;
    FftPanel *m_replayFftPanel = nullptr;
    ParameterPanel *m_paramPanel = nullptr;
    ParameterPanel *m_replayParamPanel = nullptr;
    MeasurePanel *m_measurePanel = nullptr;
    MeasurePanel *m_replayMeasurePanel = nullptr;
    ProtocolPanel *m_protocolPanel = nullptr;
    ProtocolPanel *m_replayProtocolPanel = nullptr;

    QMenu *m_viewMenu = nullptr;
    QMenu *m_layoutMenu = nullptr;
    QToolButton *m_layoutButton = nullptr;
    QByteArray m_preZenDockState;
    DecodeBus m_reservedDecodeBus = DecodeBus::Serial;

    QFutureWatcher<MeasureBatchResult> m_measurementWorker;
    WaveformModel *m_measuredModel = nullptr;
    QList<int> m_measuredChannels;
    quint64 m_measurementRevision = 0;
    quint64 m_workerRevision = 0;
    int m_workerMeasureRange = 0;
    bool m_measurementInFlight = false;
    bool m_measurementPending = false;
    bool m_pendingStatsSample = false;

    QFutureWatcher<AutoSetWorkerResult> m_autoSetWatcher;
    quint64 m_autoSetGeneration = 0;

    bool m_running = false;
    bool m_stopping = false;
    bool m_recordingMode = false;
    bool m_scopeArchive = false;
    bool m_storageArchive = true;
    bool m_scopeAutoTrigger = false;
    bool m_scopeTriggerPolicyChosen = false;
    bool m_storageAutoTrigger = false;
    bool m_sessionArchive = false;
    bool m_sessionRecordingMode = false;
    bool m_finiteAcquisition = false;
    bool m_singleCapture = false;
    bool m_repeatCapture = false;
    bool m_captureViewportPlaced = false;
    bool m_autoRollEnabled = false;

    void sendTimeProbe(bool apply);
    void populateTimeZoneMenu(QMenu *menu);
    void applyDisplayTimeZone(const QString &tzId, bool persist, bool announce);
    void refreshTimeSyncLabelFromCache();
    QLabel *m_timeSyncLabel = nullptr;
    QToolButton *m_timeZoneBtn = nullptr;
    QMenu *m_timeZoneMenu = nullptr;
    QActionGroup *m_timeZoneActionGroup = nullptr;
    bool m_hasLastTimeStatus = false;
    time_status_t m_lastTimeStatus{};
    QTimer m_timeStatusTimer;
    int m_probeCount = 0;
    qint64 m_probeStamp = 0;
    qint64 m_bestRtt = -1;
    qint64 m_bestOffset = 0;
    bool m_applyingOffset = false;
    bool m_needCurrentOffset = false;
    QTimer m_repeatTimer;
    QTimer m_reconfigureTimer;
    QTimer m_trigWaitHoldoffTimer;
    QTimer m_autoSetProbeTimer;
    bool m_autoSetProbeActive = false;
    QPointer<WaveformWidget> m_autoSetProbeWidget;
    double m_lastLiveTimeScaleMs = -1.0;
    bool m_repeatHasTriggered = false;
    bool m_showingTriggerWait = true;
    QString m_displayedRepeatTrigState;
    QElapsedTimer m_repeatStatusTimer;
    QString m_lastRepeatStatusMessage;
    int m_repeatRoundCount = 0;
    QElapsedTimer m_statusWarningTimer;
    int m_statusWarningHoldMs = 0;
    bool m_measureVisible = true;
    bool m_protocolVisible = false;
    QAction *m_runAct = nullptr;
    QAction *m_measureAct = nullptr;
    QAction *m_protocolAct = nullptr;
    QAction *m_powerQualityAct = nullptr;
    QAction *m_continuityCheckAct = nullptr;
    QPointer<ContinuityCheckDialog> m_continuityDialog;

    bool m_syncing = false;
    QSet<WaveformWidget *> m_cursorBound;
    QSet<PlotArea *> m_timeLinkedAreas;
    QTimer *m_refreshTimer = nullptr;
    QComboBox *m_sampleRateCombo = nullptr;
    QComboBox *m_measureRangeCombo = nullptr;
    quint32 m_ctrlSeq = 0;
    QComboBox *m_scopeCombo = nullptr;
    QComboBox *m_splitCombo = nullptr;
    QToolButton *m_screenChannelButton = nullptr;
    QLabel *m_connStatusLabel = nullptr;
    QPushButton *m_connButton = nullptr;
    QPushButton *m_connSettingsBtn = nullptr;
    QTimer *m_autoConnectTimer = nullptr;
    QString m_deviceAddress = QStringLiteral("192.168.0.100");
    QString m_sharePath;
    quint16 m_devicePort = FRAME_DEFAULT_PORT;
    uint8_t m_cardRange = 0;
    uint16_t m_deviceRangeMask = 0x003fu;
    int m_deviceAnalogChannels = int(WD6522_CHANNEL_COUNT);
    bool m_hasBoardCaps = false;
    board_caps_t m_boardCaps{};
    bool m_boardSwitchPending = false;
    uint16_t m_boardSwitchSeq = 0;
    bool m_hydrateFromDevicePending = false;
    bool m_hydrateAfterSwitch = false;
    bool m_remoteRunning = false;
    bool m_remoteStandaloneActive = false;
    quint64 m_remoteRecordId = 0;
    uint16_t m_remoteDefaultBoardId = 0;
    QTimer m_activeCfgPollTimer;
    QTimer m_telemetryPollTimer;
    bool m_hostTelemetrySupported = false;
    bool m_hostControlSupported = false;
    bool m_hostControlInFlight = false;
    uint16_t m_hostControlSeq = 0;
    uint8_t m_hostControlAction = 0;
    QAction *m_restartServiceAct = nullptr;
    QAction *m_forceRebootAct = nullptr;
    QMap<uint16_t, QJsonObject> m_boardUiCache;

    enum class SaveDefaultStep {
        Idle = 0,
        PreClearFrontend,
        ChannelCfg,
        FrontendCfg,
        CouplingCfg,
        SampleRateHz,
        TrigExtCfg,
        ModuleCfg,
        SaveDefault
    };
    SaveDefaultStep m_saveDefaultStep = SaveDefaultStep::Idle;
    uint16_t m_saveDefaultSeq = 0;
    ch_cfg_t m_saveDefaultCh{};
    module_cfg_t m_saveDefaultMod{};
    AcqExtConfig m_saveDefaultExt{};

    QWidget *m_boardSwitchPod = nullptr;
    QPushButton *m_board6522Btn = nullptr;
    QPushButton *m_board7104Btn = nullptr;
    QPushButton *m_saveDefaultBtn = nullptr;
    QLabel *m_standaloneBadge = nullptr;
    QElapsedTimer m_receiveRateTimer;
    QElapsedTimer m_liveMeasureTimer;
    quint64 m_lastReceivePackets = 0;
    quint64 m_latestStreamPoint = 0;
    quint32 m_lastRecOverflowCount = 0;
    quint64 m_lastRecStatsId = 0;
    quint64 m_activeSmbRecordId = 0;
    QString m_activeSmbRecordDir;
    QPushButton *m_scopeModeButton = nullptr;
    QPushButton *m_recordingModeButton = nullptr;
    QPushButton *m_replayModeButton = nullptr;
    QPushButton *m_archiveBtn = nullptr;
    QWidget *m_liveSessionPod = nullptr;
    QWidget *m_liveRightPod = nullptr;
    QWidget *m_replaySessionPod = nullptr;
    QHBoxLayout *m_sessionStripLay = nullptr;
    QWidget *m_storageOptionsWidget = nullptr;
    QPushButton *m_storageContBtn = nullptr;
    QPushButton *m_storageTrigBtn = nullptr;
    int m_storageAcqIndex = 0;
    QWidget *m_sampleRateWidget = nullptr;
    QAction *m_autoAct = nullptr;
    QWidget *m_finiteOptionsWidget = nullptr;
    QWidget *m_memDepthWrap = nullptr;
    QComboBox *m_memDepthCombo = nullptr;
    QComboBox *m_trigPosCombo = nullptr;
    QWidget *m_manualTimingWrap = nullptr;
    QDoubleSpinBox *m_captureDuration = nullptr;
    QDoubleSpinBox *m_triggerOffset = nullptr;
    QLabel *m_captureTimingLabel = nullptr;
    QAction *m_singleAct = nullptr;
    QAction *m_replayBackAct = nullptr;
};

#endif // MAINWINDOW_H
