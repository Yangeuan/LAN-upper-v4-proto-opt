#ifndef ACQUISITIONCONTROLLER_H
#define ACQUISITIONCONTROLLER_H

#include "frame_def.h"
#include "dataparser.h"
#include "smb_record_reader.h"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QObject>
#include <QTimer>
#include <array>

class ScopeDeviceBackend;
class WaveformModel;

struct AcqExtConfig {
    uint32_t acMask = 0;
    uint32_t gndMask = 0;
    uint32_t imp50OhmMask = 0;
    uint32_t sampleRateHz = 0;
    bool useBoardFrontendCmd = false;
    bool useSampleRateHzCmd = false;
    uint16_t pulseBot01Us = 10;
    uint16_t pulseTop01Us = 1000;
    uint32_t holdoffUs = 0;
    bool pulseWidthMode = false;
    bool pulsePositive = true;
    bool autoPolicy = false;
    double userTrigLevel = 0.0;

    bool operator==(const AcqExtConfig &other) const {
        return acMask == other.acMask &&
               gndMask == other.gndMask &&
               imp50OhmMask == other.imp50OhmMask &&
               sampleRateHz == other.sampleRateHz &&
               useBoardFrontendCmd == other.useBoardFrontendCmd &&
               useSampleRateHzCmd == other.useSampleRateHzCmd &&
               pulseBot01Us == other.pulseBot01Us &&
               pulseTop01Us == other.pulseTop01Us &&
               holdoffUs == other.holdoffUs &&
               pulseWidthMode == other.pulseWidthMode &&
               pulsePositive == other.pulsePositive &&
               autoPolicy == other.autoPolicy;
    }
};

class AcquisitionController : public QObject
{
    Q_OBJECT
public:
    enum class DataMode : uint8_t { Network = FRAME_SAVE_OFF, Smb = FRAME_SAVE_SMB_SEGMENT };

    AcquisitionController(ScopeDeviceBackend *comm, WaveformModel *model, QObject *parent = nullptr);
    ~AcquisitionController();
    void setDeviceAddress(const QString &address) { m_deviceAddress = address; }
    void setSharePath(const QString &path) { m_sharePath = path; }
    void start(const ch_cfg_t &channels, const module_cfg_t &module, uint32_t uploadMask,
               DataMode mode, quint32 sampleRate, bool repeat = false, uint8_t cardRange = 0,
               bool force = false, bool quietRepeat = false, const AcqExtConfig &ext = {});
    void restartFiniteCapture(bool force = false);
    void restartFiniteCapture(const ch_cfg_t &channels, const module_cfg_t &module,
                              uint32_t uploadMask, bool force = false, const AcqExtConfig &ext = {});
    bool reconfigure(const ch_cfg_t &channels, const module_cfg_t &module,
                     uint32_t uploadMask, bool singleShot = false, const AcqExtConfig &ext = {});
    bool matchesConfig(const ch_cfg_t &channels, const module_cfg_t &module,
                       uint32_t uploadMask, const AcqExtConfig &ext = {}) const;
    uint32_t activeUploadMask() const { return m_pendingRestart ? m_pendingUploadMask : m_uploadMask; }
    quint32 activeSampleLenUnits() const { return m_pendingRestart ? m_pendingModule.sample_len_k : m_module.sample_len_k; }
    qint32 activePostTrgUnits() const { return m_pendingRestart ? m_pendingModule.post_trg_k : m_module.post_trg_k; }
    quint32 activeSampleRate() const { return m_sampleRate; }
    bool canPreemptSingleShot() const;
    void stop();
    void forceTrigger();
    bool canForceTrigger() const;
    bool isForcePending() const { return m_forceRequested || m_forceReplyPending || m_expectedCommand == CMD_FORCE_TRIGGER; }
    quint8 lastCompletedTriggerEvent() const { return m_lastCompletedTriggerEvent; }
    bool takePulseFilterRejected();
    QString forceTriggerStatus() const;
    bool takeForceAfterFinish();
    static quint32 rawHistoryCapacity(quint32 mask);
    void setUploadMask(uint32_t mask);
    void setExtAcMaskLive(uint32_t acMask);
    void resumeShareReading();

signals:
    void acquisitionFinished(bool finite, bool complete, const QString &message);
    void shareReadingResumed(bool finite);
    void progress(const QString &message);
    void forceTriggerAvailabilityChanged();
    void triggerCaptured(quint8 event);
    void continuousStreamReset();
    void continuousPreviewSnapshotReady(double durationMs);
    void smbRecordStarted(quint64 recordId, const QString &directory);

private:
    enum class State { Idle, Configuring, Running, Stopping };

    void beginStop(bool userStop);
    bool canUpdateUploadMaskLive(uint32_t mask) const;
    void launchPendingRestart();
    void sendAfterChannelCfg();
    void sendAfterModuleCfg();
    void onCommandResponse(uint8_t cmd, uint16_t seq, const QByteArray &data);
    void onCommandFailed(uint16_t seq, int32_t status);
    void sendForceRequest();
    void onUploadArrived(uint32_t mask, uint64_t firstPoint, uint64_t totalPoints, uint16_t pointCount);
    void onPreviewDataArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                              uint16_t decim, uint16_t pointCount, uint8_t flags, uint8_t triggerEvent);
    void onAcquisitionDone(uint64_t recordId);
    void onDisconnected();
    void pollShare();
    void onShareResult();
    void onShareTimeout();
    void finish(bool complete, const QString &message, bool keepRecord = false);
    bool loadFiniteCapture(quint32 mask, quint64 points, quint8 triggerEvent, bool skipPulseScreen = false);
    void onPulseScreenFinished();
    bool loadFinitePreviewCapture(quint32 mask, quint64 previewPoints, quint32 effectiveRate,
                                  quint16 decim, quint8 triggerEvent);
    bool loadContinuousPreviewSnapshot(quint32 mask, quint64 previewPoints);
    void queueCapturePreview();
    void updateCapturePreview();
    void applyCaptureParameters();
    WaveFileTrigger captureTrigger() const;
    uint32_t activeHardwareAcMask() const;
    bool isFinite() const { return m_module.acq_mode == 0; }
    bool isStoredTriggerRun() const { return m_storedTriggerRun; }
    quint64 configuredPoints() const { return quint64(m_module.sample_len_k) * FRAME_CAPTURE_UNIT_POINTS; }
    bool hasSmbRecord() const { return m_dataMode == DataMode::Smb && m_record.recordId != 0; }

    ScopeDeviceBackend *m_comm;
    WaveformModel *m_model;
    State m_state = State::Idle;
    DataMode m_dataMode = DataMode::Network;
    uint8_t m_expectedCommand = 0;
    uint16_t m_expectedSeq = 0;
    bool m_stopAfterStart = false;
    bool m_userStopRequested = false;
    bool m_preClearingFrontend = false;
    bool m_pendingRestart = false;
    bool m_pendingRestartForce = false;
    bool m_quietRepeat = false;
    bool m_forceRequested = false;
    bool m_forceOnStart = false;
    bool m_forceReplyPending = false;
    bool m_forceAfterFinish = false;
    bool m_pulseFilterRejected = false;
    uint16_t m_forceSeq = 0;
    bool m_pendingUploadMaskAck = false;
    uint16_t m_uploadMaskSeq = 0;
    uint32_t m_toggledUploadBits = 0;
    bool m_storedTriggerRun = false;
    quint32 m_armedTriggerId = 0;
    quint8 m_lastTriggerEvent = FRAME_TRIGGER_EVENT_ARMED;
    quint8 m_lastCompletedTriggerEvent = 0;
    ch_cfg_t m_channels{};
    module_cfg_t m_module{};
    uint32_t m_uploadMask = 0;
    AcqExtConfig m_ext{};
    ch_cfg_t m_pendingChannels{};
    module_cfg_t m_pendingModule{};
    uint32_t m_pendingUploadMask = 0;
    AcqExtConfig m_pendingExt{};
    quint32 m_sampleRate = 0;
    quint32 m_previewCapacity = 0;
    uint8_t m_cardRange = 0;
    uint32_t m_seenMask = 0;
    bool m_networkGap = false;
    std::array<quint64, WD6522_CHANNEL_COUNT> m_nextPoint{};
    QString m_deviceAddress;
    QString m_sessionAddress;
    QString m_sharePath;
    QTimer m_keepaliveTimer;
    QTimer m_softwareTriggerTimer;
    QTimer m_networkDoneTimer;
    QTimer m_capturePreviewTimer;
    QElapsedTimer m_pulseSearchTimer;

    SmbReadRequest m_record;
    QString m_sessionShare;
    bool m_smbLivePreview = false;
    bool m_previewSnapshotActive = false;
    bool m_previewSnapshotViewportSynced = false;
    quint16 m_previewDecim = 1;
    quint64 m_previewWindowStart = 0;
    quint64 m_previewReceivedPoints = 0;
    quint64 m_previewLatestFullPoints = 0;
    QElapsedTimer m_previewStatusTimer;
    bool m_seenEnd = false;
    quint32 m_segmentCount = 0;
    quint64 m_recordTotal = 0;
    qint32 m_recordStatus = 0;
    QTimer m_sharePollTimer;
    QTimer m_shareWatchdog;
    struct PulseScreenResult {
        quint64 generation = 0;
        quint32 mask = 0;
        quint64 points = 0;
        quint8 triggerEvent = 0;
        bool accepted = true;
    };
    QFutureWatcher<SmbReadResult> m_reader;
    QFutureWatcher<PulseScreenResult> m_pulseScreenWatcher;
    bool m_readPending = false;
    bool m_pulseScreenPending = false;
    quint64 m_generation = 0;
    quint64 m_readGeneration = 0;
};

#endif
