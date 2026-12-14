#include "acquisition_controller.h"
#include "dataparser.h"
#include "scope_dsp.h"
#include "scope_thread_pools.h"

#include "scope_device_backend.h"
#include "waveformmodel.h"
#include "voltageconverter.h"

#include <QDir>
#include <QtAlgorithms>
#include <QtConcurrentRun>
#include <QtEndian>
#include <cmath>
#include <cstring>

namespace {
constexpr int kSharePollMs = 200;
constexpr int kShareFinishTimeoutMs = 30000;
constexpr int kCapturePreviewMs = 80;
}

AcquisitionController::AcquisitionController(ScopeDeviceBackend *comm, WaveformModel *model, QObject *parent)
    : QObject(parent), m_comm(comm), m_model(model)
{
    m_keepaliveTimer.setInterval(2000);
    connect(&m_keepaliveTimer, &QTimer::timeout, m_comm, &ScopeDeviceBackend::sendKeepalive);
    m_softwareTriggerTimer.setSingleShot(true);
    m_softwareTriggerTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_softwareTriggerTimer, &QTimer::timeout, this, [this]() {
        m_expectedCommand = CMD_SOFT_TRIGGER;
        m_expectedSeq = m_comm->sendSoftTrigger();
    });
    m_networkDoneTimer.setSingleShot(true);
    m_networkDoneTimer.setInterval(5000);
    connect(&m_networkDoneTimer, &QTimer::timeout, this, [this]() {
        finish(false, QStringLiteral("已收到定长波形的末段，等待 0x20 超时，采集未确认完成"));
    });
    m_capturePreviewTimer.setSingleShot(true);
    m_capturePreviewTimer.setInterval(kCapturePreviewMs);
    connect(&m_capturePreviewTimer, &QTimer::timeout, this, &AcquisitionController::updateCapturePreview);
    connect(m_comm, &ScopeDeviceBackend::commandResponse, this, &AcquisitionController::onCommandResponse);
    connect(m_comm, &ScopeDeviceBackend::commandFailed, this, &AcquisitionController::onCommandFailed);
    connect(m_comm, &ScopeDeviceBackend::uploadArrived, this, &AcquisitionController::onUploadArrived);
    connect(m_comm, &ScopeDeviceBackend::previewDataArrived, this, &AcquisitionController::onPreviewDataArrived);
    connect(m_comm, &ScopeDeviceBackend::triggeredAcqCompleted, this, &AcquisitionController::onAcquisitionDone);
    connect(m_comm, &ScopeDeviceBackend::triggerEventReceived, this, [this](quint32 armId, quint8 event) {
        if (m_state != State::Running || !isFinite() || !armId) return;
        m_armedTriggerId = event == FRAME_TRIGGER_EVENT_ARMED ? armId : 0;
        m_lastTriggerEvent = event;
        if (event == FRAME_TRIGGER_EVENT_FORCED) m_forceRequested = false;
        if (event != FRAME_TRIGGER_EVENT_ARMED) emit triggerCaptured(event);
        if (!m_quietRepeat || event != FRAME_TRIGGER_EVENT_ARMED)
            m_model->setExternalState(triggerEventText(event));
        emit forceTriggerAvailabilityChanged();
    });
    connect(m_comm, &ScopeDeviceBackend::triggerRoundPublished, this, [this](quint64 recordId, quint32 round) {
        if (m_state != State::Running || !hasSmbRecord() || !isStoredTriggerRun() ||
            m_record.recordId != recordId || round <= m_record.notifiedRound) return;
        m_record.notifiedRound = round;
        if (m_smbLivePreview) {
            emit progress(QStringLiteral("设备记录 %1，已保存 %2 轮触发 · 实时预览中")
                              .arg(m_record.recordId).arg(round));
            return;
        }
        if (!m_sharePollTimer.isActive()) pollShare();
    });
    connect(m_comm, &ScopeDeviceBackend::disconnected, this, &AcquisitionController::onDisconnected);
    connect(m_comm, &ScopeDeviceBackend::connected, this, [this]() {
        if (!hasSmbRecord() || m_sessionAddress != m_deviceAddress) return;
        if (m_state == State::Idle) resumeShareReading();
        if (m_state == State::Running) m_keepaliveTimer.start();
    });
    m_sharePollTimer.setSingleShot(true);
    connect(&m_sharePollTimer, &QTimer::timeout, this, &AcquisitionController::pollShare);
    m_shareWatchdog.setSingleShot(true);
    m_shareWatchdog.setInterval(kShareFinishTimeoutMs);
    connect(&m_shareWatchdog, &QTimer::timeout, this, &AcquisitionController::onShareTimeout);
    connect(&m_reader, &QFutureWatcher<SmbReadResult>::finished, this, &AcquisitionController::onShareResult);
    connect(&m_pulseScreenWatcher, &QFutureWatcher<PulseScreenResult>::finished,
            this, &AcquisitionController::onPulseScreenFinished);
}

AcquisitionController::~AcquisitionController()
{
    ++m_generation;
    if (m_reader.isRunning()) m_reader.waitForFinished();
    if (m_pulseScreenWatcher.isRunning()) m_pulseScreenWatcher.waitForFinished();
}

quint32 AcquisitionController::rawHistoryCapacity(quint32 mask)
{
    constexpr quint32 totalPoints = WD_LIVE_RAW_BUDGET_BYTES / sizeof(qint16);
    const quint32 perChannel = totalPoints / qMax(1u, qPopulationCount(mask));
    quint32 capacity = 1u << 20;
    while (capacity < WD_LIVE_RAW_MAX_POINTS && capacity <= perChannel / 2) capacity *= 2;
    return capacity;
}

uint32_t AcquisitionController::activeHardwareAcMask() const
{
    if (!m_comm) return 0u;
    if (m_comm->supportsHardwareCoupling() || (m_comm->supportsBoardCaps() && m_ext.useBoardFrontendCmd))
        return m_ext.acMask;
    return 0u;
}

void AcquisitionController::start(const ch_cfg_t &channels, const module_cfg_t &module,
                                  uint32_t uploadMask, DataMode mode, quint32 sampleRate, bool repeat,
                                  uint8_t cardRange, bool force, bool quietRepeat, const AcqExtConfig &ext)
{
    if (m_state != State::Idle) return;
    if (!m_comm->isConnected()) {
        emit acquisitionFinished(module.acq_mode == 0, false, QStringLiteral("设备未连接"));
        return;
    }
    ++m_generation;
    m_channels = channels;
    m_module = module;
    m_ext = ext;
    m_dataMode = mode;
    m_storedTriggerRun = repeat && mode == DataMode::Smb && isFinite();
    m_uploadMask = uploadMask;
    if (mode == DataMode::Smb && !m_uploadMask)
        m_uploadMask = channels.enable_mask & (0u - channels.enable_mask);
    m_previewCapacity = rawHistoryCapacity(m_uploadMask);
    if (isFinite()) {
        quint32 needed = 1u << 12;
        while (needed < configuredPoints() && needed < m_previewCapacity) needed *= 2;
        m_previewCapacity = needed;
        if (configuredPoints() > m_previewCapacity) {
            emit acquisitionFinished(true, false, QStringLiteral("采集时长超过当前显示通道的缓存容量"));
            return;
        }
        if (mode == DataMode::Smb && m_comm->supportsSmbPreview())
            m_previewCapacity = qMax<quint32>(m_previewCapacity, 16384u);
    }
    m_sampleRate = sampleRate;
    m_cardRange = cardRange;
    m_sessionAddress = m_deviceAddress;
    m_sessionShare = m_sharePath;
    m_record = {};
    m_smbLivePreview = false;
    m_previewSnapshotActive = false;
    m_previewSnapshotViewportSynced = false;
    m_previewDecim = 1;
    m_previewWindowStart = 0;
    m_previewReceivedPoints = 0;
    m_previewLatestFullPoints = 0;
    m_previewStatusTimer.invalidate();
    m_seenEnd = false;
    m_seenMask = 0;
    m_networkGap = false;
    m_nextPoint.fill(0);
    m_stopAfterStart = false;
    m_userStopRequested = false;
    m_preClearingFrontend = false;
    m_pendingRestart = false;
    m_pendingRestartForce = false;
    m_quietRepeat = quietRepeat;
    m_pendingUploadMaskAck = false;
    m_toggledUploadBits = 0;
    m_forceRequested = force;
    m_forceOnStart = false;
    m_forceReplyPending = false;
    m_forceAfterFinish = false;
    m_pulseFilterRejected = false;
    if (!quietRepeat) m_pulseSearchTimer.invalidate();
    m_armedTriggerId = 0;
    m_lastTriggerEvent = FRAME_TRIGGER_EVENT_ARMED;
    if (!quietRepeat) m_lastCompletedTriggerEvent = 0;
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto &channel = m_model->channelWritable(ch);
        const bool activeUpload = (m_uploadMask & (1u << ch)) != 0;
        if (activeUpload) {
            m_model->ensureChannelRing(ch, m_previewCapacity);
        } else if (channel.ring && channel.ring->capacity() > (1u << 12)) {
            channel.ring = std::make_unique<SpscRingI16>(1u << 12);
        }
        if (isFinite()) {
            // The ring is staging storage. Leave the last completed waveform on screen.
            channel.offlineData = true;
            if (channel.ring) channel.ring->clear();
        }
    }
    m_state = State::Configuring;
    if (m_ext.useBoardFrontendCmd && m_comm->supportsBoardCaps()) {
        m_preClearingFrontend = true;
        m_expectedCommand = CMD_SET_CH_FRONTEND;
        m_expectedSeq = m_comm->sendSetChFrontend(ch_frontend_cfg_t{0u, 0u, 0u});
    } else {
        m_preClearingFrontend = false;
        m_expectedCommand = CMD_SET_CH_CFG;
        m_expectedSeq = m_comm->sendSetChCfg(m_channels);
    }
    emit forceTriggerAvailabilityChanged();
}

void AcquisitionController::restartFiniteCapture(bool force)
{
    if (isFinite())
        start(m_channels, m_module, m_uploadMask, m_dataMode, m_sampleRate, false, m_cardRange, force, !force, m_ext);
}

void AcquisitionController::restartFiniteCapture(const ch_cfg_t &channels, const module_cfg_t &module,
                                                 uint32_t uploadMask, bool force, const AcqExtConfig &ext)
{
    if (m_state == State::Idle && module.acq_mode == 0)
        start(channels, module, uploadMask, m_dataMode, m_sampleRate, false, m_cardRange, force, !force, ext);
}

bool AcquisitionController::matchesConfig(const ch_cfg_t &channels, const module_cfg_t &module,
                                          uint32_t uploadMask, const AcqExtConfig &ext) const
{
    const ch_cfg_t &activeChannels = m_pendingRestart ? m_pendingChannels : m_channels;
    const module_cfg_t &activeModule = m_pendingRestart ? m_pendingModule : m_module;
    const uint32_t activeMask = m_pendingRestart ? m_pendingUploadMask : m_uploadMask;
    const AcqExtConfig &activeExt = m_pendingRestart ? m_pendingExt : m_ext;
    const bool hwCouple = m_comm && m_comm->supportsHardwareCoupling();
    const bool hwExt = m_comm && m_comm->supportsExtTrigger();
    const bool hwCaps = m_comm && m_comm->supportsBoardCaps();
    const bool sameExt = ((!hwCouple && !(hwCaps && (activeExt.useBoardFrontendCmd || ext.useBoardFrontendCmd))) ||
                          activeExt.acMask == ext.acMask) &&
                         (!hwCaps || (activeExt.useBoardFrontendCmd == ext.useBoardFrontendCmd &&
                                      (!ext.useBoardFrontendCmd ||
                                       (activeExt.gndMask == ext.gndMask &&
                                        activeExt.imp50OhmMask == ext.imp50OhmMask)) &&
                                      activeExt.useSampleRateHzCmd == ext.useSampleRateHzCmd &&
                                      (!ext.useSampleRateHzCmd || activeExt.sampleRateHz == ext.sampleRateHz))) &&
                         (!hwExt || (activeExt.pulseBot01Us == ext.pulseBot01Us &&
                                     activeExt.pulseTop01Us == ext.pulseTop01Us &&
                                     activeExt.holdoffUs == ext.holdoffUs)) &&
                         activeExt.pulseWidthMode == ext.pulseWidthMode &&
                         activeExt.pulsePositive == ext.pulsePositive &&
                         activeExt.autoPolicy == ext.autoPolicy;
    return sameExt &&
           activeMask == uploadMask &&
           activeChannels.enable_mask == channels.enable_mask &&
           std::memcmp(activeChannels.range_code, channels.range_code, sizeof(activeChannels.range_code)) == 0 &&
           activeModule.acq_mode == module.acq_mode &&
           activeModule.trg_mode == module.trg_mode &&
           activeModule.trg_ch == module.trg_ch &&
           activeModule.trg_edge == module.trg_edge &&
           activeModule.trg_level_uv == module.trg_level_uv &&
           activeModule.clk_mask == module.clk_mask &&
           activeModule.sample_len_k == module.sample_len_k &&
           activeModule.post_trg_k == module.post_trg_k &&
           activeModule.upload_pts == module.upload_pts;
}

bool AcquisitionController::canPreemptSingleShot() const
{
    return m_state == State::Configuring ||
           (m_state == State::Running && m_seenMask == 0 && m_lastTriggerEvent == FRAME_TRIGGER_EVENT_ARMED);
}

bool AcquisitionController::canUpdateUploadMaskLive(uint32_t mask) const
{
    if (m_state != State::Running || m_pendingRestart || isFinite() ||
        m_dataMode != DataMode::Network || !m_comm->isConnected() ||
        (mask & ~m_channels.enable_mask) != 0)
        return false;
    const quint32 targetCapacity = rawHistoryCapacity(mask);
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        if (!(mask & (1u << ch))) continue;
        const auto &ring = m_model->channel(ch).ring;
        if (!ring || ring->capacity() < qMin<quint32>(targetCapacity, 1u << 20))
            return false;
    }
    return true;
}

bool AcquisitionController::reconfigure(const ch_cfg_t &channels, const module_cfg_t &module,
                                        uint32_t uploadMask, bool singleShot, const AcqExtConfig &ext)
{
    if (m_dataMode != DataMode::Network || !m_comm->isConnected() || m_userStopRequested)
        return false;
    if (m_state != State::Idle && matchesConfig(channels, module, uploadMask, ext))
        return false;

    const bool hwCouple = m_comm->supportsHardwareCoupling();
    const bool hwCaps = m_comm->supportsBoardCaps();
    if (!isFinite() && module.acq_mode == 1 &&
        ((!hwCouple && !(hwCaps && (m_ext.useBoardFrontendCmd || ext.useBoardFrontendCmd))) || m_ext.acMask == ext.acMask) &&
        (!hwCaps || (m_ext.useBoardFrontendCmd == ext.useBoardFrontendCmd &&
                     m_ext.gndMask == ext.gndMask &&
                     m_ext.imp50OhmMask == ext.imp50OhmMask &&
                     m_ext.useSampleRateHzCmd == ext.useSampleRateHzCmd &&
                     m_ext.sampleRateHz == ext.sampleRateHz)) &&
        m_channels.enable_mask == channels.enable_mask &&
        std::memcmp(m_channels.range_code, channels.range_code, sizeof(m_channels.range_code)) == 0 &&
        m_module.clk_mask == module.clk_mask &&
        canUpdateUploadMaskLive(uploadMask)) {
        m_ext = ext;
        setUploadMask(uploadMask);
        return true;
    }

    if (m_state == State::Running && singleShot && !canPreemptSingleShot())
        return false;

    m_pendingRestart = true;
    m_pendingRestartForce = false;
    m_pendingChannels = channels;
    m_pendingModule = module;
    m_pendingUploadMask = uploadMask;
    m_pendingExt = ext;

    if (m_state == State::Idle) {
        launchPendingRestart();
        return true;
    }
    if (m_state == State::Configuring) {
        if (m_expectedCommand == CMD_START_ACQ) {
            m_stopAfterStart = true;
            emit forceTriggerAvailabilityChanged();
            emit progress(QStringLiteral("正在应用新参数..."));
        }
        return true;
    }
    if (m_state == State::Running) {
        beginStop(false);
        return true;
    }
    return true;
}

void AcquisitionController::launchPendingRestart()
{
    const ch_cfg_t channels = m_pendingChannels;
    const module_cfg_t module = m_pendingModule;
    const uint32_t uploadMask = m_pendingUploadMask;
    const AcqExtConfig ext = m_pendingExt;
    const bool force = m_pendingRestartForce;
    m_pendingRestart = false;
    m_pendingRestartForce = false;
    const quint32 rate = (ext.useSampleRateHzCmd && ext.sampleRateHz > 0) ? ext.sampleRateHz : m_sampleRate;
    m_state = State::Idle;
    start(channels, module, uploadMask, m_dataMode, rate, false, m_cardRange, force, false, ext);
}

void AcquisitionController::stop()
{
    m_userStopRequested = true;
    m_pendingRestart = false;
    m_pendingRestartForce = false;
    if (m_state == State::Idle) return;
    if (m_state == State::Stopping) {
        emit forceTriggerAvailabilityChanged();
        emit progress(QStringLiteral("正在停止采集，等待设备收尾"));
        return;
    }
    if (m_stopAfterStart) return;
    beginStop(true);
}

void AcquisitionController::beginStop(bool userStop)
{
    if (m_state == State::Idle || m_state == State::Stopping) return;
    m_forceRequested = false;
    m_forceReplyPending = false;
    m_pendingUploadMaskAck = false;
    m_toggledUploadBits = 0;
    if (m_state == State::Configuring) {
        if (m_expectedCommand == CMD_START_ACQ) {
            m_stopAfterStart = true;
            emit forceTriggerAvailabilityChanged();
            emit progress(userStop ? QStringLiteral("正在等待启动应答，收到后停止采集")
                                   : QStringLiteral("正在应用新参数..."));
        } else if (userStop) {
            finish(false, QStringLiteral("采集已取消"));
        }
        return;
    }
    m_keepaliveTimer.stop();
    m_softwareTriggerTimer.stop();
    m_networkDoneTimer.stop();
    m_capturePreviewTimer.stop();
    m_model->clearCapturePreview();
    m_comm->setWaveformReceptionEnabled(false);
    m_comm->setPreviewReceptionEnabled(false);
    m_state = State::Stopping;
    m_armedTriggerId = 0;
    emit forceTriggerAvailabilityChanged();
    if (m_comm->isConnected() && m_sessionAddress == m_deviceAddress) {
        m_expectedCommand = CMD_STOP_ACQ;
        m_expectedSeq = m_comm->sendStopAcq();
    }
    if (hasSmbRecord()) m_shareWatchdog.start();
    emit progress(userStop ? QStringLiteral("正在停止采集，等待设备收尾")
                           : QStringLiteral("正在应用新参数..."));
}

bool AcquisitionController::canForceTrigger() const
{
    if (m_comm->supportsForceCapture())
        return isFinite() && (m_state == State::Configuring || m_state == State::Running) &&
               !m_stopAfterStart && !m_forceRequested && !m_forceReplyPending;
    return m_state == State::Running && m_comm->supportsAutoForce() && m_armedTriggerId &&
           m_expectedCommand != CMD_FORCE_TRIGGER;
}

QString AcquisitionController::forceTriggerStatus() const
{
    if (m_state == State::Stopping) return QStringLiteral("正在停止，等待设备收尾。");
    if (m_comm->supportsForceCapture())
        return m_forceRequested || m_forceReplyPending ? QStringLiteral("强制触发已请求，等待波形。")
                                                       : QStringLiteral("点击强制采一轮。");
    if (m_expectedCommand == CMD_FORCE_TRIGGER) return QStringLiteral("正在发送强制触发。");
    if (canForceTrigger()) return QStringLiteral("正在等待边沿，可以强制触发本轮。");
    if (m_state == State::Running && m_lastTriggerEvent != FRAME_TRIGGER_EVENT_ARMED)
        return QStringLiteral("本轮已触发。下一轮进入等待后可再次操作。");
    if (m_state == State::Running) return QStringLiteral("等待板卡布防。");
    if (m_state == State::Configuring) return QStringLiteral("正在下发本轮采集配置。");
    return QStringLiteral("等待下一轮布防。");
}

void AcquisitionController::forceTrigger()
{
    if (m_pendingRestart && !m_userStopRequested && m_comm->supportsForceCapture()) {
        m_pendingRestartForce = true;
        m_forceRequested = true;
        emit forceTriggerAvailabilityChanged();
        return;
    }
    if (!canForceTrigger()) return;
    if (m_comm->supportsForceCapture()) {
        m_forceRequested = true;
        if (m_state == State::Running) sendForceRequest();
        emit forceTriggerAvailabilityChanged();
        return;
    }
    m_expectedCommand = CMD_FORCE_TRIGGER;
    m_expectedSeq = m_comm->sendForceTrigger(m_armedTriggerId);
    emit forceTriggerAvailabilityChanged();
}

void AcquisitionController::sendForceRequest()
{
    m_forceReplyPending = true;
    m_forceSeq = m_comm->sendForceTrigger(0);
}

bool AcquisitionController::takeForceAfterFinish()
{
    const bool force = m_forceAfterFinish;
    m_forceAfterFinish = false;
    return force;
}

bool AcquisitionController::takePulseFilterRejected()
{
    const bool rejected = m_pulseFilterRejected;
    m_pulseFilterRejected = false;
    return rejected;
}

void AcquisitionController::setExtAcMaskLive(uint32_t acMask)
{
    m_ext.acMask = acMask;
}

void AcquisitionController::sendAfterChannelCfg()
{
    m_expectedCommand = CMD_SET_MODULE_CFG;
    m_expectedSeq = m_comm->sendModuleCfg(m_module, isFinite() &&
        (m_comm->supportsForceCapture() || (m_module.trg_mode && m_comm->supportsAutoForce())));
}

void AcquisitionController::sendAfterModuleCfg()
{
    m_expectedCommand = CMD_SET_UPLOAD_MASK;
    m_expectedSeq = m_comm->sendSetUploadMask(m_dataMode == DataMode::Smb ? 0 : m_uploadMask);
}

void AcquisitionController::onCommandResponse(uint8_t cmd, uint16_t seq, const QByteArray &data)
{
    if (cmd == CMD_FORCE_TRIGGER && m_forceReplyPending && seq == m_forceSeq) {
        m_forceReplyPending = false;
        m_softwareTriggerTimer.stop();
        emit forceTriggerAvailabilityChanged();
        return;
    }
    if (cmd == CMD_SET_UPLOAD_MASK && m_pendingUploadMaskAck && seq == m_uploadMaskSeq) {
        if (data.size() != static_cast<int>(sizeof(status_resp_t)) ||
            static_cast<uint8_t>(data.at(0)) != cmd ||
            qFromLittleEndian<qint32>(data.constData() + 1) != FRAME_STATUS_OK) {
            m_pendingUploadMaskAck = false;
            m_toggledUploadBits = 0;
            return;
        }
        m_seenMask &= m_uploadMask & ~m_toggledUploadBits;
        m_pendingUploadMaskAck = false;
        m_toggledUploadBits = 0;
        return;
    }
    if (cmd != m_expectedCommand || seq != m_expectedSeq) return;
    if (cmd != CMD_START_ACQ) {
        if (data.size() != static_cast<int>(sizeof(status_resp_t)) ||
            static_cast<uint8_t>(data.at(0)) != cmd) {
            onCommandFailed(seq, -2);
            return;
        }
        if (qFromLittleEndian<qint32>(data.constData() + 1) != FRAME_STATUS_OK) return;
    }
    if (m_state == State::Configuring && m_pendingRestart && !m_userStopRequested &&
        cmd != CMD_START_ACQ) {
        launchPendingRestart();
        return;
    }
    switch (cmd) {
    case CMD_SET_CH_CFG:
        if (m_ext.useBoardFrontendCmd && m_comm->supportsBoardCaps()) {
            const ch_frontend_cfg_t feCfg{m_ext.acMask, m_ext.gndMask, m_ext.imp50OhmMask};
            m_expectedCommand = CMD_SET_CH_FRONTEND;
            m_expectedSeq = m_comm->sendSetChFrontend(feCfg);
        } else if (m_comm->supportsHardwareCoupling()) {
            m_expectedCommand = CMD_SET_CH_COUPLING;
            m_expectedSeq = m_comm->sendSetChCoupling(m_ext.acMask);
        } else if (m_ext.useSampleRateHzCmd && m_ext.sampleRateHz > 0 && m_comm->supportsBoardCaps()) {
            m_expectedCommand = CMD_SET_SAMPLE_RATE_HZ;
            m_expectedSeq = m_comm->sendSetSampleRateHz(m_ext.sampleRateHz);
        } else {
            sendAfterChannelCfg();
        }
        break;
    case CMD_SET_CH_FRONTEND:
        if (m_preClearingFrontend) {
            m_preClearingFrontend = false;
            m_expectedCommand = CMD_SET_CH_CFG;
            m_expectedSeq = m_comm->sendSetChCfg(m_channels);
            break;
        }
        if (m_ext.useSampleRateHzCmd && m_ext.sampleRateHz > 0 && m_comm->supportsBoardCaps()) {
            m_expectedCommand = CMD_SET_SAMPLE_RATE_HZ;
            m_expectedSeq = m_comm->sendSetSampleRateHz(m_ext.sampleRateHz);
        } else {
            sendAfterChannelCfg();
        }
        break;
    case CMD_SET_CH_COUPLING:
        if (m_ext.useSampleRateHzCmd && m_ext.sampleRateHz > 0 && m_comm->supportsBoardCaps()) {
            m_expectedCommand = CMD_SET_SAMPLE_RATE_HZ;
            m_expectedSeq = m_comm->sendSetSampleRateHz(m_ext.sampleRateHz);
        } else {
            sendAfterChannelCfg();
        }
        break;
    case CMD_SET_SAMPLE_RATE_HZ:
        sendAfterChannelCfg();
        break;
    case CMD_SET_MODULE_CFG:
        if (m_comm->supportsExtTrigger() && isFinite() && m_module.trg_mode != FRAME_TRIGGER_SOFTWARE) {
            const trig_ext_cfg_t extCfg{m_ext.pulseBot01Us, m_ext.pulseTop01Us, m_ext.holdoffUs};
            m_expectedCommand = CMD_SET_TRIG_EXT;
            m_expectedSeq = m_comm->sendSetTrigExt(extCfg);
        } else {
            sendAfterModuleCfg();
        }
        break;
    case CMD_SET_TRIG_EXT:
        sendAfterModuleCfg();
        break;
    case CMD_SET_UPLOAD_MASK: {
        if (m_dataMode == DataMode::Smb && m_comm->supportsSmbPreview()) {
            m_smbLivePreview = true;
            m_expectedCommand = CMD_SET_SMB_PREVIEW;
            m_expectedSeq = m_comm->sendSetSmbPreview(m_uploadMask, 50, 8192);
        } else {
            const save_cfg_t save{isStoredTriggerRun() ? uint8_t(FRAME_SAVE_SMB_TRIGGER_RUN)
                                                      : static_cast<uint8_t>(m_dataMode)};
            m_expectedCommand = CMD_SAVE_DATA;
            m_expectedSeq = m_comm->sendSaveData(save);
        }
        break;
    }
    case CMD_SET_SMB_PREVIEW: {
        const save_cfg_t save{isStoredTriggerRun() ? uint8_t(FRAME_SAVE_SMB_TRIGGER_RUN)
                                                  : static_cast<uint8_t>(m_dataMode)};
        m_expectedCommand = CMD_SAVE_DATA;
        m_expectedSeq = m_comm->sendSaveData(save);
        break;
    }
    case CMD_SAVE_DATA:
        m_expectedCommand = CMD_START_ACQ;
        m_forceOnStart = m_forceRequested;
        m_expectedSeq = m_comm->sendStartAcq(m_forceOnStart);
        break;
    case CMD_START_ACQ: {
        if (data.size() != static_cast<int>(sizeof(record_ref_t))) {
            m_comm->sendStopAcq();
            finish(false, QStringLiteral("启动应答长度错误"));
            return;
        }
        const quint64 recordId = qFromLittleEndian<quint64>(data.constData());
        const bool smb = m_dataMode == DataMode::Smb;
        if (smb != (recordId != 0)) {
            m_comm->sendStopAcq();
            finish(false, QStringLiteral("启动应答的记录号与所选模式不匹配"));
            return;
        }
        m_state = State::Running;
        m_expectedCommand = 0;
        emit forceTriggerAvailabilityChanged();
        if (!isFinite()) {
            applyCaptureParameters();
            m_model->clearAllBuffers();
            emit continuousStreamReset();
        }
        m_comm->setWaveformReceptionEnabled(!smb);
        m_comm->setPreviewReceptionEnabled(smb && m_smbLivePreview);
        m_keepaliveTimer.start();
        if (!m_pulseSearchTimer.isValid()) m_pulseSearchTimer.start();
        if (!m_quietRepeat && isFinite() && m_module.trg_mode != FRAME_TRIGGER_SOFTWARE) {
            qInfo().noquote() << QStringLiteral("[ACQ] 通道触发 CH%1，沿=%2，门限 %3 µV")
                .arg(m_module.trg_ch).arg(m_module.trg_edge).arg(m_module.trg_level_uv);
        }
        if (!m_quietRepeat && isFinite())
            qInfo().noquote() << QStringLiteral("[ACQ] 定长 %1 点/通道，采样率 %2 Hz，触发偏移 %3 K点，通道掩码 0x%4")
                .arg(configuredPoints()).arg(m_sampleRate)
                .arg(m_module.post_trg_k).arg(m_channels.enable_mask, 8, 16, QLatin1Char('0'));
        if (smb) {
            const QString shareRoot = m_sessionShare.isEmpty()
                ? QStringLiteral("//%1/WD6522_RECORDS").arg(m_sessionAddress) : m_sessionShare;
            m_record.directory = QDir(shareRoot).filePath(QString::number(recordId));
            m_record.recordId = recordId;
            emit smbRecordStarted(recordId, m_record.directory);
            m_record.channelMask = m_channels.enable_mask;
            m_record.previewMask = m_uploadMask;
            m_record.sampleRate = m_sampleRate;
            m_record.previewCapacity = m_previewCapacity;
            if (isStoredTriggerRun())
                m_record.triggerRunPoints = quint32(configuredPoints());
            if (m_smbLivePreview) {
                m_record.endOnly = true;
                m_previewStatusTimer.start();
                emit progress(QStringLiteral("设备记录 %1 · %2").arg(recordId).arg(
                    isStoredTriggerRun() ? QStringLiteral("等待触发 · 实时预览中")
                    : isFinite() ? QStringLiteral("等待采集完成 · 实时预览中")
                                 : QStringLiteral("连续存储 · 实时预览中")));
            } else {
                emit progress(QStringLiteral("设备记录 %1，%2").arg(recordId).arg(
                    isStoredTriggerRun() ? QStringLiteral("等待首轮触发波形")
                    : isFinite() ? QStringLiteral("等待采集完成") : QStringLiteral("等待首段发布")));
                if (!isFinite() || isStoredTriggerRun()) pollShare();
            }
        } else if (!m_quietRepeat || !isFinite()) {
            emit progress(isFinite() ? QStringLiteral("网络定长采集，等待触发")
                                     : QStringLiteral("网络连续采集运行中"));
        }
        if (m_stopAfterStart) {
            m_stopAfterStart = false;
            beginStop(m_userStopRequested);
        } else {
            if (m_forceRequested && !m_forceOnStart) sendForceRequest();
            if (!m_forceOnStart && isFinite() && m_module.trg_mode == 0 && !isStoredTriggerRun()) {
                const double waitMs = qMax(0, -m_module.post_trg_k) * 1024000.0 /
                                      m_sampleRate;
                m_softwareTriggerTimer.start(static_cast<int>(std::ceil(waitMs)));
            }
        }
        break;
    }
    case CMD_SOFT_TRIGGER:
        m_expectedCommand = 0;
        m_lastTriggerEvent = FRAME_TRIGGER_EVENT_SOFTWARE;
        emit triggerCaptured(m_lastTriggerEvent);
        m_model->setExternalState(triggerEventText(m_lastTriggerEvent));
        if (!m_quietRepeat) emit progress(QStringLiteral("定长采集中，等待首批样点"));
        break;
    case CMD_FORCE_TRIGGER:
        m_expectedCommand = 0;
        m_armedTriggerId = 0;
        emit forceTriggerAvailabilityChanged();
        break;
    case CMD_STOP_ACQ:
        m_expectedCommand = 0;
        if (hasSmbRecord()) {
            pollShare();
        } else if (m_pendingRestart && !m_userStopRequested && m_comm->isConnected()) {
            launchPendingRestart();
        } else {
            const bool complete = !isFinite() && !m_networkGap;
            finish(complete, isFinite() ? QStringLiteral("已停止，定长采集未完成")
                 : m_networkGap ? QStringLiteral("已停止，网络样点存在缺口") : QStringLiteral("网络采集已停止"));
        }
        break;
    default:
        break;
    }
}

void AcquisitionController::onCommandFailed(uint16_t seq, int32_t status)
{
    if (m_pendingUploadMaskAck && seq == m_uploadMaskSeq) {
        m_pendingUploadMaskAck = false;
        m_toggledUploadBits = 0;
        emit progress(QStringLiteral("切换上传通道失败（状态 %1）").arg(status));
        return;
    }
    if (m_forceReplyPending && seq == m_forceSeq) {
        m_forceReplyPending = false;
        if (status == FRAME_STATUS_IO_ERROR) {
            emit progress(QStringLiteral("设备执行强制触发失败，正在停止采集。"));
            stop();
        } else if (status == FRAME_STATUS_BAD_STATE && !isStoredTriggerRun()) {
            emit progress(QStringLiteral("本轮已触发，将强制采集下一轮。"));
        } else {
            m_forceRequested = false;
            emit progress(QStringLiteral("设备未确认强制触发（状态 %1）。").arg(status));
        }
        emit forceTriggerAvailabilityChanged();
        return;
    }
    if (m_expectedCommand == CMD_SOFT_TRIGGER && seq == m_expectedSeq &&
        status == FRAME_STATUS_BAD_STATE &&
        (m_forceRequested || m_lastTriggerEvent == FRAME_TRIGGER_EVENT_FORCED)) {
        m_expectedCommand = 0;
        return;
    }
    if (!m_expectedCommand || seq != m_expectedSeq) return;
    if (m_expectedCommand == CMD_FORCE_TRIGGER && status != FRAME_STATUS_IO_ERROR) {
        m_expectedCommand = 0;
        if (status == FRAME_STATUS_BAD_STATE) m_armedTriggerId = 0;
        emit forceTriggerAvailabilityChanged();
        emit progress(status == FRAME_STATUS_BAD_STATE
            ? QStringLiteral("本轮已触发或已结束")
            : QStringLiteral("未确认强制触发（状态 %1）").arg(status));
        return;
    }
    if (m_expectedCommand == CMD_STOP_ACQ && hasSmbRecord()) {
        m_expectedCommand = 0;
        emit progress(QStringLiteral("停止应答异常，继续核对设备记录的结束状态"));
        pollShare();
        return;
    }
    if (m_state == State::Running || (m_expectedCommand == CMD_START_ACQ && status == -1))
        m_comm->sendStopAcq();
    if (hasSmbRecord()) {
        m_expectedCommand = 0;
        m_state = State::Stopping;
        m_keepaliveTimer.stop();
        m_shareWatchdog.start();
        pollShare();
        emit progress(QStringLiteral("采集控制应答异常，继续核对设备记录"));
        return;
    }
    finish(false, QStringLiteral("采集命令 0x%1 失败，状态 %2")
           .arg(m_expectedCommand, 2, 16, QLatin1Char('0')).arg(status));
}

void AcquisitionController::onUploadArrived(uint32_t mask, uint64_t firstPoint,
                                            uint64_t totalPoints, uint16_t pointCount)
{
    if (m_state != State::Running) return;
    const bool finite = isFinite();
    bool gap = (mask & ~m_channels.enable_mask) != 0 ||
               (finite && (totalPoints != configuredPoints() || (mask & ~m_uploadMask)));
    for (int ch = 0; ch < static_cast<int>(WD6522_CHANNEL_COUNT); ++ch) {
        const uint32_t bit = 1u << ch;
        if (!(mask & bit)) continue;
        if (!finite && !(m_uploadMask & bit)) continue;
        const bool skipGapCheck = !finite && (m_toggledUploadBits & bit);
        if (!skipGapCheck && (finite || (m_seenMask & bit)) && firstPoint != m_nextPoint[ch]) {
            if (!m_networkGap && !gap)
                qWarning().noquote() << QStringLiteral("[ACQ] CH%1 点号不连续，期望 %2，收到 %3，本帧 %4 点")
                    .arg(ch).arg(m_nextPoint[ch]).arg(firstPoint).arg(pointCount);
            gap = true;
        }
        m_nextPoint[ch] = firstPoint + pointCount;
    }
    m_seenMask |= finite ? mask : (mask & m_uploadMask);
    if (gap && !m_networkGap) {
        m_networkGap = true;
        m_model->clearCapturePreview();
        qWarning().noquote() << QStringLiteral("[ACQ] 波形帧校验失败，掩码 0x%1，首点 %2，总点数 %3")
            .arg(mask, 8, 16, QLatin1Char('0')).arg(firstPoint).arg(totalPoints);
        emit progress(QStringLiteral("网络波形出现点号缺口或点数不符"));
    }
    const auto &prevCompleted = m_model->completedCapture();
    const bool longCapture = configuredPoints() * 1000ULL >= quint64(qMax(1u, m_sampleRate)) * 500ULL;
    const bool needProgressivePreview = hasSmbRecord() || longCapture ||
        !prevCompleted.received || prevCompleted.points != int(configuredPoints()) ||
        (prevCompleted.mask & m_uploadMask) != m_uploadMask;
    if (finite && !m_networkGap && needProgressivePreview) queueCapturePreview();
    if (finite && m_state == State::Running && firstPoint + pointCount == configuredPoints() &&
        !m_networkDoneTimer.isActive())
        m_networkDoneTimer.start();
}

void AcquisitionController::onAcquisitionDone(uint64_t recordId)
{
    if (m_state == State::Idle || m_state == State::Configuring ||
        (!isFinite() && !(hasSmbRecord() && m_smbLivePreview)) ||
        recordId != m_record.recordId) return;
    if (hasSmbRecord()) {
        if (m_smbLivePreview) m_comm->setPreviewReceptionEnabled(false);
        if (isStoredTriggerRun() || m_smbLivePreview) {
            m_state = State::Stopping;
            m_keepaliveTimer.stop();
        }
        if (!m_shareWatchdog.isActive()) m_shareWatchdog.start();
        pollShare();
        return;
    }
    if (m_state == State::Stopping) return;
    const quint64 points = configuredPoints();
    bool complete = !m_networkGap && (m_seenMask & m_uploadMask) == m_uploadMask;
    for (int ch = 0; ch < static_cast<int>(WD6522_CHANNEL_COUNT); ++ch) {
        if (!(m_uploadMask & (1u << ch)) || m_nextPoint[ch] == points) continue;
        qWarning().noquote() << QStringLiteral("[ACQ] CH%1 定长末点不符，期望 %2，收到至 %3")
            .arg(ch).arg(points).arg(m_nextPoint[ch]);
        complete = false;
    }
    const bool softwarePulseScreen = complete &&
        (!m_comm || !m_comm->supportsExtTrigger()) &&
        m_ext.pulseWidthMode && m_dataMode == DataMode::Network &&
        m_lastTriggerEvent == FRAME_TRIGGER_EVENT_EDGE &&
        m_module.trg_ch < m_model->numChannels() && (m_uploadMask & (1u << m_module.trg_ch));

    if (softwarePulseScreen) {
        const auto &srcChannel = m_model->channel(m_module.trg_ch);
        if (srcChannel.ring && !m_pulseScreenPending) {
            const uint32_t hwAc = activeHardwareAcMask();
            const quint32 totalCount = static_cast<quint32>(qMin<quint64>(points, srcChannel.ring->capacity()));
            const double sampleRate = double(m_sampleRate);
            const double maxUs = double(m_ext.pulseTop01Us) * 0.1;
            const double trigIdxGlobal = double(-m_module.post_trg_k * 1024);
            ChannelConditionParams params = srcChannel.conditionParams(
                (hwAc & (1u << m_module.trg_ch)) != 0, m_sampleRate);
            params.rangeVpp = VoltageConverter::nominalRangeForCode(m_channels.range_code[m_module.trg_ch]);
            params.cardRange = m_cardRange;

            // Slice ONLY local window around trigIdx (instead of copying & converting 64M pts = 512 MB!)
            const bool needFullAc = (params.coupling == CouplingMode::AC && !params.hardwareAcApplied);
            const int bwSettle = (params.bwLimitHz > 0 && sampleRate > 0.0)
                ? qBound(64, int(std::ceil(3.0 * sampleRate / double(params.bwLimitHz))), 16384) : 0;
            const qint64 pulseMaxPts = qMax<qint64>(2048, qint64(std::ceil(maxUs * 1e-6 * sampleRate)) * 2 + 1024);
            const qint64 sliceLo = needFullAc ? 0 : qMax<qint64>(0, qint64(std::floor(trigIdxGlobal)) - qMax<qint64>(2048, bwSettle + 1024));
            const qint64 sliceHi = needFullAc ? qint64(totalCount) : qMin<qint64>(qint64(totalCount), qint64(std::ceil(trigIdxGlobal)) + pulseMaxPts);
            const quint32 sliceCount = static_cast<quint32>(qMax<qint64>(0, sliceHi - sliceLo));
            const quint64 backOff = quint64(qMax<qint64>(0, qint64(totalCount) - sliceHi));
            QVector<qint16> candidate(static_cast<int>(sliceCount));
            candidate.resize(static_cast<int>(srcChannel.ring->readWindowBack(candidate.data(), sliceCount, backOff)));
            const double trigIdx = trigIdxGlobal - double(sliceLo);

            const double userTrigLevel = m_ext.userTrigLevel;
            const bool pulsePositive = m_ext.pulsePositive;
            const double minUs = double(m_ext.pulseBot01Us) * 0.1;
            const bool autoTimedOut = m_ext.autoPolicy && m_pulseSearchTimer.isValid() &&
                                      m_pulseSearchTimer.elapsed() >= FRAME_TRIGGER_AUTO_TIMEOUT_MS;
            const quint64 gen = ++m_generation;
            const quint32 mask = m_uploadMask;
            const quint8 trigEv = m_lastTriggerEvent;
            m_pulseScreenPending = true;
            m_networkDoneTimer.stop();
            m_pulseScreenWatcher.setFuture(QtConcurrent::run(ScopeThreadPools::computePool(),
                [gen, mask, points, trigEv, candidate, params, sampleRate, trigIdx,
                 userTrigLevel, pulsePositive, minUs, maxUs, autoTimedOut]() -> PulseScreenResult {
                    PulseScreenResult res;
                    res.generation = gen;
                    res.mask = mask;
                    res.points = points;
                    res.triggerEvent = trigEv;
                    const QVector<double> phys = ScopeDsp::conditionSamples(
                        candidate.constData(), candidate.size(), params);
                    double widthUs = 0.0;
                    const bool okWidth = ScopeDsp::measurePulseWidthAtIndex(
                        phys, sampleRate, trigIdx, userTrigLevel, pulsePositive, &widthUs);
                    if (!okWidth || widthUs < minUs || widthUs > maxUs) {
                        if (autoTimedOut) {
                            res.triggerEvent = FRAME_TRIGGER_EVENT_AUTO;
                            res.accepted = true;
                        } else {
                            res.accepted = false;
                        }
                    } else {
                        res.accepted = true;
                    }
                    return res;
                }));
            return;
        }
    }

    bool accepted = true;
    if (complete) accepted = loadFiniteCapture(m_uploadMask, points, m_lastTriggerEvent, false);
    if (!accepted) {
        m_pulseFilterRejected = true;
        finish(true, QStringLiteral("脉宽筛选重采"));
        return;
    }
    m_pulseSearchTimer.restart();
    const quint8 shownEvent = m_lastCompletedTriggerEvent ? m_lastCompletedTriggerEvent : m_lastTriggerEvent;
    finish(complete, complete ? QStringLiteral("网络定长采集完成，%1 点/通道%2").arg(points)
                                 .arg(shownEvent ? QStringLiteral(" · ") + triggerEventText(shownEvent)
                                                 : QString())
                             : QStringLiteral("已收到定长结束通知，网络样点不完整"));
}

void AcquisitionController::onPulseScreenFinished()
{
    m_pulseScreenPending = false;
    const PulseScreenResult res = m_pulseScreenWatcher.result();
    if (res.generation != m_generation || m_state != State::Running)
        return;
    if (!res.accepted) {
        m_pulseFilterRejected = true;
        finish(true, QStringLiteral("脉宽筛选重采"));
        return;
    }
    loadFiniteCapture(res.mask, res.points, res.triggerEvent, true);
    m_pulseSearchTimer.restart();
    const quint8 shownEvent = m_lastCompletedTriggerEvent ? m_lastCompletedTriggerEvent : res.triggerEvent;
    finish(true, QStringLiteral("网络定长采集完成，%1 点/通道%2").arg(res.points)
                     .arg(shownEvent ? QStringLiteral(" · ") + triggerEventText(shownEvent)
                                     : QString()));
}

void AcquisitionController::onDisconnected()
{
    m_keepaliveTimer.stop();
    m_softwareTriggerTimer.stop();
    m_comm->setWaveformReceptionEnabled(false);
    m_comm->setPreviewReceptionEnabled(false);
    m_armedTriggerId = 0;
    emit forceTriggerAvailabilityChanged();
    if (m_state == State::Idle) return;
    if (hasSmbRecord()) {
        m_expectedCommand = 0;
        m_smbLivePreview = false;
        m_record.endOnly = false;
        if (isStoredTriggerRun()) m_state = State::Stopping;
        m_shareWatchdog.start();
        pollShare();
        emit progress(QStringLiteral("设备连接断开，从已校验段继续读取设备记录 %1").arg(m_record.recordId));
    } else {
        finish(false, QStringLiteral("设备连接断开，采集结束状态未确认"));
    }
}

void AcquisitionController::setUploadMask(uint32_t mask)
{
    if (m_state != State::Running || isFinite() || m_dataMode != DataMode::Network ||
        !m_comm->isConnected() || m_uploadMask == mask) return;
    m_toggledUploadBits |= (m_uploadMask ^ mask);
    m_seenMask &= mask;
    m_uploadMask = mask;
    m_pendingUploadMaskAck = true;
    m_uploadMaskSeq = m_comm->sendSetUploadMask(mask);
}

void AcquisitionController::pollShare()
{
    if (!hasSmbRecord() || m_state == State::Idle || m_readPending) return;
    m_sharePollTimer.stop();
    m_readPending = true;
    m_readGeneration = m_generation;
    m_record.readEnd = !m_seenEnd && (!isStoredTriggerRun() ||
        (m_state == State::Stopping && m_expectedCommand != CMD_STOP_ACQ));
    const SmbReadRequest request = m_record;
    m_reader.setFuture(QtConcurrent::run(ScopeThreadPools::replayIoPool(),
                                         [request]() { return readSmbRecord(request); }));
}

void AcquisitionController::onShareResult()
{
    m_readPending = false;
    if (!hasSmbRecord() || m_state == State::Idle) return;
    if (m_readGeneration != m_generation) {
        pollShare();
        return;
    }
    const SmbReadResult result = m_reader.result();
    if (!result.error.isEmpty()) {
        if (isStoredTriggerRun() && m_state == State::Running && m_comm->isConnected())
            m_comm->sendStopAcq();
        finish(false, QStringLiteral("设备记录 %1 校验失败：%2").arg(m_record.recordId).arg(result.error));
        return;
    }
    if (m_smbLivePreview) {
        if (result.hasEnd) {
            if (result.triggerEvent) {
                if (result.triggerEvent == FRAME_TRIGGER_EVENT_FORCED &&
                    m_lastTriggerEvent != FRAME_TRIGGER_EVENT_FORCED)
                    m_forceRequested = false;
                m_lastTriggerEvent = result.triggerEvent;
            }
            if (isStoredTriggerRun()) {
                const QString message = result.status == 0
                    ? QStringLiteral("设备记录 %1 已结束，共保存 %2 轮触发")
                    : QStringLiteral("设备记录 %1 提前结束，已保存 %2 轮触发");
                finish(result.status == 0, message.arg(m_record.recordId).arg(result.segmentCount));
            } else {
                const bool consistent = !isFinite() || result.totalPoints == configuredPoints();
                const bool complete = (result.status == 0) && consistent;
                QString message;
                if (complete) {
                    message = QStringLiteral("设备记录 %1 完成，%2 段，%3 点/通道%4")
                        .arg(m_record.recordId).arg(result.segmentCount).arg(result.totalPoints)
                        .arg(isFinite() && m_lastTriggerEvent
                             ? QStringLiteral(" · ") + triggerEventText(m_lastTriggerEvent) : QString());
                } else if (result.status == 0) {
                    message = QStringLiteral("设备记录 %1 未完整结束，采样点数校验失败").arg(m_record.recordId);
                } else {
                    message = QStringLiteral("设备记录 %1 未完整结束（状态 %2，已保存 %3 点/通道）")
                        .arg(m_record.recordId).arg(result.status).arg(result.totalPoints);
                }
                finish(complete, message);
            }
        } else {
            m_sharePollTimer.start(kSharePollMs);
        }
        return;
    }
    if (isStoredTriggerRun()) {
        if (result.round) {
            for (int ch = 0; ch < result.channels.size(); ++ch) {
                const auto &samples = result.channels[ch];
                if (samples.isEmpty()) continue;
                auto *ring = m_model->ensureChannelRing(ch, m_previewCapacity);
                if (!ring) continue;
                ring->clear();
                ring->write(samples.constData(), samples.size());
            }
            m_record.lastRound = result.round;
            loadFiniteCapture(m_record.previewMask, configuredPoints(), result.triggerEvent);
            emit progress(QStringLiteral("设备记录 %1，已保存 %2 轮触发%3")
                              .arg(m_record.recordId).arg(result.round)
                              .arg(result.triggerEvent ? QStringLiteral(" · ") + triggerEventText(result.triggerEvent)
                                                       : QString()));
        }
        if (result.hasEnd) {
            const QString message = result.status == 0
                ? QStringLiteral("设备记录 %1 已结束，共保存 %2 轮触发")
                : QStringLiteral("设备记录 %1 提前结束，已保存 %2 轮触发");
            finish(result.status == 0, message.arg(m_record.recordId).arg(result.segmentCount));
        } else {
            m_sharePollTimer.start(kSharePollMs);
        }
        return;
    }
    if (result.hasEnd) {
        m_seenEnd = true;
        m_recordStatus = result.status;
        m_segmentCount = result.segmentCount;
        m_recordTotal = result.totalPoints;
        if (result.triggerEvent) {
            if (result.triggerEvent == FRAME_TRIGGER_EVENT_FORCED &&
                m_lastTriggerEvent != FRAME_TRIGGER_EVENT_FORCED)
                m_forceRequested = false;
            m_lastTriggerEvent = result.triggerEvent;
        }
        m_shareWatchdog.start();
    }
    const quint64 nextPoint = m_record.firstPoint + result.pointsInSegment;
    if ((isFinite() && nextPoint > configuredPoints()) ||
        (m_seenEnd && (m_record.segmentIndex > m_segmentCount || nextPoint > m_recordTotal ||
         (result.pointsInSegment && m_record.segmentIndex == m_segmentCount)))) {
        finish(false, QStringLiteral("设备记录 %1 分段计数或点数不匹配").arg(m_record.recordId));
        return;
    }
    if (result.pointsInSegment) {
        for (int ch = 0; ch < result.channels.size(); ++ch) {
            const auto &samples = result.channels[ch];
            if (!samples.isEmpty()) {
                if (auto *ring = m_model->ensureChannelRing(ch, m_previewCapacity))
                    ring->writeAt(samples.constData(), samples.size(), m_record.firstPoint);
            }
        }
        if (isFinite())
            queueCapturePreview();
        else
            m_model->notifyDataArrived(m_record.previewMask, m_record.firstPoint, nextPoint);
        m_record.firstPoint = nextPoint;
        ++m_record.segmentIndex;
        if (m_shareWatchdog.isActive()) m_shareWatchdog.start();
        emit progress(QStringLiteral("设备记录 %1，已读取 %2 段，%3 点/通道")
                      .arg(m_record.recordId).arg(m_record.segmentIndex).arg(nextPoint));
    }
    if (m_seenEnd && m_record.segmentIndex == m_segmentCount) {
        const bool consistent = m_record.firstPoint == m_recordTotal &&
                                (!isFinite() || m_recordTotal == configuredPoints());
        const bool complete = m_recordStatus == 0 && consistent;
        if (complete && isFinite()) loadFiniteCapture(m_record.previewMask, m_recordTotal, m_lastTriggerEvent);
        QString message;
        if (complete)
            message = QStringLiteral("设备记录 %1 完成，%2 段，%3 点/通道%4")
                .arg(m_record.recordId).arg(m_segmentCount).arg(m_recordTotal)
                .arg(isFinite() && m_lastTriggerEvent ? QStringLiteral(" · ") + triggerEventText(m_lastTriggerEvent)
                                                      : QString());
        else if (m_recordStatus == 0)
            message = QStringLiteral("设备记录 %1 未完整结束，采样点数校验失败").arg(m_record.recordId);
        else
            message = QStringLiteral("设备记录 %1 未完整结束（状态 %2，已读取 %3 点/通道）")
                .arg(m_record.recordId).arg(m_recordStatus).arg(m_record.firstPoint);
        finish(complete, message);
    } else if (result.pointsInSegment) {
        pollShare();
    } else {
        m_sharePollTimer.start(kSharePollMs);
    }
}

void AcquisitionController::onShareTimeout()
{
    if (hasSmbRecord() && m_state != State::Idle)
        finish(false, QStringLiteral("设备记录 %1 未确认完成，已校验 %2 段")
               .arg(m_record.recordId).arg(m_record.segmentIndex), true);
}

void AcquisitionController::resumeShareReading()
{
    if (m_state != State::Idle) return;
    if (!hasSmbRecord()) {
        emit progress(QStringLiteral("没有待继续读取的设备记录"));
        return;
    }
    m_state = State::Stopping;
    emit shareReadingResumed(isFinite());
    emit progress(QStringLiteral("继续读取设备记录 %1，从第 %2 段开始")
                  .arg(m_record.recordId).arg(m_record.segmentIndex));
    m_shareWatchdog.start();
    pollShare();
}

void AcquisitionController::applyCaptureParameters()
{
    const uint32_t hwAc = activeHardwareAcMask();
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        if (!(m_channels.enable_mask & (1u << ch))) continue;
        auto &channel = m_model->channelWritable(ch);
        channel.sampleRate = m_sampleRate;
        channel.rangeVpp = VoltageConverter::nominalRangeForCode(m_channels.range_code[ch]);
        channel.cardRange = m_cardRange;
        channel.hwAcCoupled = (hwAc & (1u << ch)) != 0;
    }
}

WaveFileTrigger AcquisitionController::captureTrigger() const
{
    const bool channel = m_module.trg_mode != FRAME_TRIGGER_SOFTWARE;
    return {-m_module.post_trg_k * 1024, channel, m_module.trg_level_uv,
            channel ? int(m_module.trg_ch) : -1, channel ? m_module.trg_edge : quint8(0),
            m_lastTriggerEvent};
}

bool AcquisitionController::loadFiniteCapture(quint32 mask, quint64 points, quint8 triggerEvent, bool skipPulseScreen)
{
    const uint32_t hwAc = activeHardwareAcMask();
    const bool softwarePulseScreen = !skipPulseScreen &&
        (!m_comm || !m_comm->supportsExtTrigger()) &&
        m_ext.pulseWidthMode && m_dataMode == DataMode::Network &&
        triggerEvent == FRAME_TRIGGER_EVENT_EDGE &&
        m_module.trg_ch < m_model->numChannels() && (mask & (1u << m_module.trg_ch));

    if (softwarePulseScreen) {
        const auto &srcChannel = m_model->channel(m_module.trg_ch);
        if (!srcChannel.ring) return false;
        const quint32 totalCount = static_cast<quint32>(qMin<quint64>(points, srcChannel.ring->capacity()));
        ChannelConditionParams params = srcChannel.conditionParams((hwAc & (1u << m_module.trg_ch)) != 0, m_sampleRate);
        params.rangeVpp = VoltageConverter::nominalRangeForCode(m_channels.range_code[m_module.trg_ch]);
        params.cardRange = m_cardRange;
        const double minUs = double(m_ext.pulseBot01Us) * 0.1;
        const double maxUs = double(m_ext.pulseTop01Us) * 0.1;
        const double trigIdxGlobal = double(-m_module.post_trg_k * 1024);
        const bool needFullAc = (params.coupling == CouplingMode::AC && !params.hardwareAcApplied);
        const int bwSettle = (params.bwLimitHz > 0 && m_sampleRate > 0)
            ? qBound(64, int(std::ceil(3.0 * double(m_sampleRate) / double(params.bwLimitHz))), 16384) : 0;
        const qint64 pulseMaxPts = qMax<qint64>(2048, qint64(std::ceil(maxUs * 1e-6 * double(m_sampleRate))) * 2 + 1024);
        const qint64 sliceLo = needFullAc ? 0 : qMax<qint64>(0, qint64(std::floor(trigIdxGlobal)) - qMax<qint64>(2048, bwSettle + 1024));
        const qint64 sliceHi = needFullAc ? qint64(totalCount) : qMin<qint64>(qint64(totalCount), qint64(std::ceil(trigIdxGlobal)) + pulseMaxPts);
        const quint32 sliceCount = static_cast<quint32>(qMax<qint64>(0, sliceHi - sliceLo));
        const quint64 backOff = quint64(qMax<qint64>(0, qint64(totalCount) - sliceHi));
        QVector<qint16> candidate(static_cast<int>(sliceCount));
        candidate.resize(static_cast<int>(srcChannel.ring->readWindowBack(candidate.data(), sliceCount, backOff)));
        const QVector<double> phys = ScopeDsp::conditionSamples(candidate.constData(), candidate.size(), params);
        const double trigIdx = trigIdxGlobal - double(sliceLo);
        double widthUs = 0.0;
        const bool okWidth = ScopeDsp::measurePulseWidthAtIndex(
            phys, double(m_sampleRate), trigIdx, m_ext.userTrigLevel, m_ext.pulsePositive, &widthUs);
        if (!okWidth || widthUs < minUs || widthUs > maxUs) {
            if (m_ext.autoPolicy && m_pulseSearchTimer.isValid() &&
                m_pulseSearchTimer.elapsed() >= FRAME_TRIGGER_AUTO_TIMEOUT_MS) {
                triggerEvent = FRAME_TRIGGER_EVENT_AUTO;
            } else {
                return false;
            }
        }
    }

    m_lastCompletedTriggerEvent = triggerEvent;
    applyCaptureParameters();
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto &channel = m_model->channelWritable(ch);
        if (!(mask & (1u << ch)) || !channel.ring) {
            channel.samples.clear();
            channel.processedSamples.clear();
            continue;
        }
        const quint32 count = static_cast<quint32>(qMin<quint64>(points, channel.ring->capacity()));
        if (!channel.samples.isDetached()) channel.samples = QVector<qint16>(int(count));
        else channel.samples.resize(int(count));
        channel.samples.resize(int(channel.ring->readLatest(channel.samples.data(), count)));
        channel.offlineData = true;
    }
    WaveFileTrigger trigger = captureTrigger();
    trigger.event = triggerEvent;
    double exactTriggerPoint = double(trigger.point);
    if (triggerEvent == FRAME_TRIGGER_EVENT_EDGE && trigger.channelTrigger &&
        trigger.source >= 0 && trigger.source < m_model->numChannels() &&
        (mask & (1u << trigger.source))) {
        const auto &srcChannel = m_model->channel(trigger.source);
        const auto &srcSamples = srcChannel.samples;
        if (srcSamples.size() >= 4 && trigger.point >= 0 && trigger.point < srcSamples.size()) {
            const double pinScale = VoltageConverter::makeK(
                VoltageConverter::nominalRangeForCode(m_channels.range_code[trigger.source]),
                1.0, m_cardRange);
            const double levelPinV = trigger.levelUv / 1000000.0;
            // WD6522 hardware pulse trigger latches at the trailing edge of the pulse:
            // falling edge for POS_PULSE (8), rising edge for NEG_PULSE (4).
            const bool fallingPin = (trigger.edge == FRAME_TRIG_EDGE_FALLING ||
                                     trigger.edge == FRAME_TRIG_EDGE_POS_PULSE);
            exactTriggerPoint = ScopeDsp::refineTriggerCrossing(
                srcSamples.constData(), srcSamples.size(), int(trigger.point),
                pinScale, srcChannel.offsetV, levelPinV, fallingPin, 64);
        }
    }
    const qint64 endPoint = qint64(points) + qint64(m_module.post_trg_k) * 1024;
    m_model->setCaptureEndMs(endPoint * 1000.0 / m_sampleRate);
    m_model->commitCompletedCapture(mask, int(points), m_sampleRate, m_channels, m_cardRange,
                                    trigger, triggerEvent, exactTriggerPoint, hwAc);
    m_model->notifyDataArrived(mask, 0, points);
    return true;
}

bool AcquisitionController::loadFinitePreviewCapture(quint32 mask, quint64 previewPoints,
                                                     quint32 effectiveRate, quint16 decim,
                                                     quint8 triggerEvent)
{
    const uint32_t hwAc = activeHardwareAcMask();
    if (triggerEvent) m_lastCompletedTriggerEvent = triggerEvent;
    applyCaptureParameters();
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto &channel = m_model->channelWritable(ch);
        if (!(mask & (1u << ch)) || !channel.ring) {
            channel.samples.clear();
            channel.processedSamples.clear();
            continue;
        }
        channel.sampleRate = effectiveRate;
        const quint32 count = static_cast<quint32>(qMin<quint64>(previewPoints, channel.ring->capacity()));
        if (!channel.samples.isDetached()) channel.samples = QVector<qint16>(int(count));
        else channel.samples.resize(int(count));
        channel.samples.resize(int(channel.ring->readLatest(channel.samples.data(), count)));
        channel.offlineData = true;
    }
    WaveFileTrigger trigger = captureTrigger();
    const qint64 origTrigPt = trigger.point;
    if (decim <= 1) {
        trigger.point = origTrigPt - qint64(m_previewWindowStart);
    } else {
        trigger.point = qRound(double(origTrigPt) / double(qMax<quint16>(1u, decim)));
    }
    trigger.event = triggerEvent;
    double exactTriggerPoint = double(trigger.point);
    if (decim <= 1 && triggerEvent == FRAME_TRIGGER_EVENT_EDGE && trigger.channelTrigger &&
        trigger.source >= 0 && trigger.source < m_model->numChannels() &&
        (mask & (1u << trigger.source))) {
        const auto &srcChannel = m_model->channel(trigger.source);
        const auto &srcSamples = srcChannel.samples;
        if (srcSamples.size() >= 4 && trigger.point >= 0 && trigger.point < srcSamples.size()) {
            const double pinScale = VoltageConverter::makeK(
                VoltageConverter::nominalRangeForCode(m_channels.range_code[trigger.source]),
                1.0, m_cardRange);
            const double levelPinV = trigger.levelUv / 1000000.0;
            const bool fallingPin = (trigger.edge == FRAME_TRIG_EDGE_FALLING ||
                                     trigger.edge == FRAME_TRIG_EDGE_POS_PULSE);
            exactTriggerPoint = ScopeDsp::refineTriggerCrossing(
                srcSamples.constData(), srcSamples.size(), int(trigger.point),
                pinScale, srcChannel.offsetV, levelPinV, fallingPin, 64);
        }
    }
    const qint64 endRelTrig = (decim <= 1)
        ? (qint64(m_previewWindowStart + previewPoints) - origTrigPt)
        : (qint64(configuredPoints()) + qint64(m_module.post_trg_k) * 1024);
    m_model->setCaptureEndMs(double(endRelTrig) * 1000.0 / qMax<quint32>(1u, m_sampleRate));
    m_model->commitCompletedCapture(mask, int(previewPoints), effectiveRate, m_channels, m_cardRange,
                                    trigger, triggerEvent, exactTriggerPoint, hwAc);
    m_model->notifyDataArrived(mask, 0, previewPoints);
    return true;
}

static QString formatPreviewPoints(quint64 points)
{
    if (points >= 1000000000ULL)
        return QStringLiteral("%1 Gpts").arg(double(points) / 1e9, 0, 'f', 2);
    if (points >= 1000000ULL)
        return QStringLiteral("%1 Mpts").arg(double(points) / 1e6, 0, 'f', 2);
    if (points >= 1000ULL)
        return QStringLiteral("%1 Kpts").arg(double(points) / 1e3, 0, 'f', 2);
    return QStringLiteral("%1 pts").arg(points);
}

static QString formatPreviewClockSec(double seconds)
{
    const quint64 totalSec = seconds > 0.0 ? quint64(seconds) : 0ULL;
    const quint64 hrs = totalSec / 3600ULL;
    const quint64 mins = (totalSec % 3600ULL) / 60ULL;
    const quint64 secs = totalSec % 60ULL;
    return QStringLiteral("%1:%2:%3")
        .arg(hrs, 2, 10, QLatin1Char('0'))
        .arg(mins, 2, 10, QLatin1Char('0'))
        .arg(secs, 2, 10, QLatin1Char('0'));
}

bool AcquisitionController::loadContinuousPreviewSnapshot(quint32 mask, quint64 previewPoints)
{
    if (!mask || !previewPoints) return false;
    applyCaptureParameters();
    quint32 loadedPoints = 0;
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto &channel = m_model->channelWritable(ch);
        if (!(mask & (1u << ch)) || !channel.ring) continue;
        channel.sampleRate = double(qMax<quint32>(1u, m_sampleRate));
        const quint32 count = static_cast<quint32>(qMin<quint64>(previewPoints, channel.ring->capacity()));
        if (!channel.samples.isDetached()) channel.samples = QVector<qint16>(int(count));
        else channel.samples.resize(int(count));
        const quint32 got = channel.ring->readLatest(channel.samples.data(), count);
        channel.samples.resize(int(got));
        channel.offlineData = true;
        if (got > loadedPoints) loadedPoints = got;
    }
    if (!loadedPoints) return false;
    const double durationMs = double(loadedPoints) * 1000.0 / double(qMax<quint32>(1u, m_sampleRate));
    m_model->setCaptureEndMs(durationMs);
    m_model->notifyDataArrived(mask, 0, loadedPoints);
    if (!m_previewSnapshotViewportSynced) {
        m_previewSnapshotViewportSynced = true;
        emit continuousPreviewSnapshotReady(durationMs);
    }
    return true;
}

void AcquisitionController::onPreviewDataArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                                                 uint16_t decim, uint16_t pointCount, uint8_t flags,
                                                 uint8_t triggerEvent)
{
    if (m_state != State::Running || !m_smbLivePreview) return;
    const quint16 d = qMax<quint16>(1u, decim);
    const double effRateExact = qMax(1.0, double(m_sampleRate) / double(d));
    const quint32 effRate = qMax<quint32>(1u, quint32(qRound(effRateExact)));

    if (flags & FRAME_PREVIEW_FLAG_CONTINUOUS) {
        const bool snapBoundary = (flags & (FRAME_PREVIEW_FLAG_ROUND_START | FRAME_PREVIEW_FLAG_ROUND_END)) != 0;
        if (snapBoundary || m_previewSnapshotActive) {
            m_previewSnapshotActive = true;
            m_previewDecim = d;
            if (flags & FRAME_PREVIEW_FLAG_ROUND_START) {
                m_previewWindowStart = firstPoint;
                m_previewReceivedPoints = 0;
            }
            const quint64 relEnd = (firstPoint >= m_previewWindowStart)
                ? (firstPoint - m_previewWindowStart + pointCount)
                : (firstPoint + pointCount);
            m_previewReceivedPoints = qMax<quint64>(m_previewReceivedPoints, relEnd);
            m_previewLatestFullPoints = totalPoints;
            if (flags & FRAME_PREVIEW_FLAG_ROUND_END) {
                loadContinuousPreviewSnapshot(chMask, m_previewReceivedPoints);
                if (!m_previewStatusTimer.isValid() || m_previewStatusTimer.elapsed() >= 1000) {
                    const double sec = m_sampleRate ? double(totalPoints) / m_sampleRate : 0.0;
                    emit progress(QStringLiteral("录盘中 #%1  |  时长 %2\n每路 %3  ·  1:1 实时快照 (%4 点)")
                                      .arg(m_record.recordId)
                                      .arg(formatPreviewClockSec(sec))
                                      .arg(formatPreviewPoints(totalPoints))
                                      .arg(m_previewReceivedPoints));
                    m_previewStatusTimer.restart();
                }
            }
            return;
        }

        const uint32_t previewChannels = m_uploadMask | chMask;
        if (m_previewDecim != d || m_previewLatestFullPoints == 0) {
            for (int ch = 0; ch < m_model->numChannels(); ++ch) {
                if (previewChannels & (1u << ch))
                    m_model->channelWritable(ch).sampleRate = effRateExact;
            }
        }
        m_previewDecim = d;
        m_previewLatestFullPoints = totalPoints;
        if (!m_previewStatusTimer.isValid() || m_previewStatusTimer.elapsed() >= 1000) {
            const double sec = m_sampleRate ? double(totalPoints) / m_sampleRate : 0.0;
            const QString rateText = d > 1
                ? QStringLiteral("1/%1 预览").arg(d)
                : QStringLiteral("1:1 全速连续");
            emit progress(QStringLiteral("录盘中 #%1  |  时长 %2\n每路 %3  ·  %4")
                              .arg(m_record.recordId)
                              .arg(formatPreviewClockSec(sec))
                              .arg(formatPreviewPoints(totalPoints))
                              .arg(rateText));
            m_previewStatusTimer.restart();
        }
        return;
    }

    m_previewDecim = d;
    if (flags & FRAME_PREVIEW_FLAG_ROUND_START) {
        m_previewWindowStart = firstPoint;
        m_previewReceivedPoints = 0;
    }
    const quint64 relEnd = (firstPoint >= m_previewWindowStart)
        ? (firstPoint - m_previewWindowStart + pointCount)
        : (firstPoint + pointCount);
    m_previewReceivedPoints = qMax<quint64>(m_previewReceivedPoints, relEnd);
    if (flags & FRAME_PREVIEW_FLAG_ROUND_END) {
        m_capturePreviewTimer.stop();
        loadFinitePreviewCapture(chMask, m_previewReceivedPoints, effRate, d, triggerEvent);
    } else {
        queueCapturePreview();
    }
}

void AcquisitionController::queueCapturePreview()
{
    if (!m_capturePreviewTimer.isActive()) m_capturePreviewTimer.start();
}

void AcquisitionController::updateCapturePreview()
{
    if (m_state == State::Idle || m_networkGap) return;
    const quint32 mask = m_uploadMask;
    if (m_smbLivePreview) {
        const quint16 decim = qMax<quint16>(1u, m_previewDecim);
        const quint32 effRate = qMax<quint32>(1u, m_sampleRate / decim);
        const quint64 received = m_previewReceivedPoints;
        const quint64 total = (decim <= 1)
            ? qMax<quint64>(received, qMin<quint64>(configuredPoints(), 8192u))
            : qMax<quint64>(received, qMax<quint64>(1, configuredPoints() / decim));
        WaveFileTrigger trig = captureTrigger();
        trig.point = (decim <= 1)
            ? (trig.point - qint64(m_previewWindowStart))
            : qRound(double(trig.point) / double(decim));
        if (mask && received)
            m_model->showCaptureProgress(mask, int(received), int(total), effRate,
                                         m_channels, m_cardRange, trig, activeHardwareAcMask());
        return;
    }
    quint64 received = hasSmbRecord() ? m_record.firstPoint : configuredPoints();
    if (!hasSmbRecord()) {
        for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch)
            if (mask & (1u << ch)) received = qMin(received, m_nextPoint[ch]);
    }
    if (mask && received)
        m_model->showCaptureProgress(mask, int(received), int(configuredPoints()), m_sampleRate,
                                     m_channels, m_cardRange, captureTrigger(), activeHardwareAcMask());
}

void AcquisitionController::finish(bool complete, const QString &message, bool keepRecord)
{
    m_forceAfterFinish = complete && m_state == State::Running && isFinite() &&
                         !isStoredTriggerRun() && m_forceRequested;
    m_stopAfterStart = false;
    m_userStopRequested = false;
    m_preClearingFrontend = false;
    m_pendingRestart = false;
    m_pendingRestartForce = false;
    m_quietRepeat = false;
    m_pendingUploadMaskAck = false;
    m_toggledUploadBits = 0;
    m_forceRequested = false;
    m_forceReplyPending = false;
    m_keepaliveTimer.stop();
    m_softwareTriggerTimer.stop();
    m_networkDoneTimer.stop();
    m_capturePreviewTimer.stop();
    m_model->clearCapturePreview();
    m_sharePollTimer.stop();
    m_shareWatchdog.stop();
    m_comm->setWaveformReceptionEnabled(false);
    m_comm->setPreviewReceptionEnabled(false);
    m_smbLivePreview = false;
    m_previewSnapshotActive = false;
    m_previewSnapshotViewportSynced = false;
    m_previewWindowStart = 0;
    m_pulseScreenPending = false;
    ++m_generation;
    m_state = State::Idle;
    m_expectedCommand = 0;
    m_armedTriggerId = 0;
    if (!keepRecord) m_record.recordId = 0;
    emit acquisitionFinished(isFinite(), complete, message);
    emit forceTriggerAvailabilityChanged();
}
