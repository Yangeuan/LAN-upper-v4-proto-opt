#include "unified_device_backend.h"

#include "local_pcie_backend.h"
#include "tcp_comm_manager.h"

UnifiedDeviceBackend::UnifiedDeviceBackend(WaveformModel *model,
                                           AccessMode initialMode,
                                           QObject *parent)
    : ScopeDeviceBackend(parent)
    , m_mode(initialMode)
    , m_network(new TcpCommManager(model, this))
    , m_local(new LocalPcieBackend(model, this))
{
    wireBackendSignals(m_network, AccessMode::Network);
    wireBackendSignals(m_local, AccessMode::LocalPcie);
}

UnifiedDeviceBackend::~UnifiedDeviceBackend()
{
    if (m_network) {
        m_network->disconnect(this);
        m_network->disconnectFromDevice();
    }
    if (m_local) {
        m_local->disconnect(this);
        m_local->disconnectFromDevice();
    }
}

ScopeDeviceBackend *UnifiedDeviceBackend::active() const
{
    return (m_mode == AccessMode::LocalPcie)
        ? static_cast<ScopeDeviceBackend *>(m_local)
        : static_cast<ScopeDeviceBackend *>(m_network);
}

void UnifiedDeviceBackend::wireBackendSignals(ScopeDeviceBackend *child, AccessMode childMode)
{
    if (!child) return;

    connect(child, &ScopeDeviceBackend::uploadArrived, this,
            [this, childMode](uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints, uint16_t pointCount) {
        if (m_mode == childMode) emit uploadArrived(chMask, firstPoint, totalPoints, pointCount);
    });
    connect(child, &ScopeDeviceBackend::previewDataArrived, this,
            [this, childMode](uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                              uint16_t decim, uint16_t pointCount, uint8_t flags, uint8_t triggerEvent) {
        if (m_mode == childMode)
            emit previewDataArrived(chMask, firstPoint, totalPoints, decim, pointCount, flags, triggerEvent);
    });
    connect(child, &ScopeDeviceBackend::queryIpResponded, this,
            [this, childMode](const ip_config_t &cfg) {
        if (m_mode == childMode) emit queryIpResponded(cfg);
    });
    connect(child, &ScopeDeviceBackend::deviceInfoResponded, this,
            [this, childMode](const device_info_t &info) {
        if (m_mode == childMode) emit deviceInfoResponded(info);
    });
    connect(child, &ScopeDeviceBackend::boardCapsResponded, this,
            [this, childMode](const board_caps_t &caps) {
        if (m_mode == childMode) emit boardCapsResponded(caps);
    });
    connect(child, &ScopeDeviceBackend::activeCfgResponded, this,
            [this, childMode](const active_cfg_resp_t &cfg) {
        if (m_mode == childMode) emit activeCfgResponded(cfg);
    });
    connect(child, &ScopeDeviceBackend::hostTelemetryResponded, this,
            [this, childMode](const host_telemetry_t &t) {
        if (m_mode == childMode) emit hostTelemetryResponded(t);
    });
    connect(child, &ScopeDeviceBackend::hostControlResponded, this,
            [this, childMode](uint8_t action, int32_t status) {
        if (m_mode == childMode) emit hostControlResponded(action, status);
    });
    connect(child, &ScopeDeviceBackend::timeSyncResponded, this,
            [this, childMode](time_sync_resp_t resp, qint64 received) {
        if (m_mode == childMode) emit timeSyncResponded(resp, received);
    });
    connect(child, &ScopeDeviceBackend::timeStatusResponded, this,
            [this, childMode](time_status_t st) {
        if (m_mode == childMode) emit timeStatusResponded(st);
    });
    connect(child, &ScopeDeviceBackend::triggerOptionsChanged, this, [this, childMode]() {
        if (m_mode == childMode) emit triggerOptionsChanged();
    });
    connect(child, &ScopeDeviceBackend::startAcqResponded, this,
            [this, childMode](uint64_t recordId) {
        if (m_mode == childMode) emit startAcqResponded(recordId);
    });
    connect(child, &ScopeDeviceBackend::storageInfoResponded, this,
            [this, childMode](const storage_info_t &info) {
        if (m_mode == childMode) emit storageInfoResponded(info);
    });
    connect(child, &ScopeDeviceBackend::recordsListResponded, this,
            [this, childMode](const QVector<record_ref_t> &records) {
        if (m_mode == childMode) emit recordsListResponded(records);
    });
    connect(child, &ScopeDeviceBackend::commandFailed, this,
            [this, childMode](uint16_t seq, int32_t status) {
        if (m_mode == childMode) emit commandFailed(seq, status);
    });
    connect(child, &ScopeDeviceBackend::triggeredAcqCompleted, this,
            [this, childMode](uint64_t recordId) {
        if (m_mode == childMode) emit triggeredAcqCompleted(recordId);
    });
    connect(child, &ScopeDeviceBackend::triggerRoundPublished, this,
            [this, childMode](quint64 recordId, quint32 round) {
        if (m_mode == childMode) emit triggerRoundPublished(recordId, round);
    });
    connect(child, &ScopeDeviceBackend::triggerEventReceived, this,
            [this, childMode](quint32 armId, quint8 event) {
        if (m_mode == childMode) emit triggerEventReceived(armId, event);
    });
    connect(child, &ScopeDeviceBackend::recordStatsReceived, this,
            [this, childMode](const record_stats_t &stats) {
        if (m_mode == childMode) emit recordStatsReceived(stats);
    });
    connect(child, &ScopeDeviceBackend::connected, this, [this, childMode]() {
        if (m_mode == childMode) emit connected();
    });
    connect(child, &ScopeDeviceBackend::disconnected, this, [this, childMode]() {
        if (m_mode == childMode) emit disconnected();
    });
    connect(child, &ScopeDeviceBackend::connectionStateChanged, this,
            [this, childMode](ScopeDeviceBackend::ConnState st) {
        if (m_mode == childMode) emit connectionStateChanged(st);
    });
    connect(child, &ScopeDeviceBackend::errorOccurred, this,
            [this, childMode](const QString &msg) {
        if (m_mode == childMode) emit errorOccurred(msg);
    });
    connect(child, &ScopeDeviceBackend::commandResponse, this,
            [this, childMode](uint8_t cmd, uint16_t seq, const QByteArray &payload) {
        if (m_mode == childMode) emit commandResponse(cmd, seq, payload);
    });
}

bool UnifiedDeviceBackend::setAccessMode(AccessMode mode)
{
    if (mode == m_mode) return false;
    active()->disconnectFromDevice();
    m_mode = mode;
    emit accessModeChanged(m_mode);
    emit connectionStateChanged(active()->connectionState());
    return true;
}

bool UnifiedDeviceBackend::isLocalBackend() const { return active()->isLocalBackend(); }
bool UnifiedDeviceBackend::hasLocalHardware() const { return active()->hasLocalHardware(); }
QString UnifiedDeviceBackend::localStorageRoot() const { return m_local ? m_local->localStorageRoot() : QString(); }
void UnifiedDeviceBackend::setLocalStorageRoot(const QString &dir) { if (m_local) m_local->setLocalStorageRoot(dir); }
QString UnifiedDeviceBackend::backendStatusText() const { return active()->backendStatusText(); }
void UnifiedDeviceBackend::rescanLocalBoards() { if (m_local) m_local->rescanLocalBoards(); }

void UnifiedDeviceBackend::connectToDevice(const QHostAddress &addr, quint16 port) { active()->connectToDevice(addr, port); }
void UnifiedDeviceBackend::disconnectFromDevice() { active()->disconnectFromDevice(); }
void UnifiedDeviceBackend::expectPeerRestart(int delayMs) { active()->expectPeerRestart(delayMs); }
bool UnifiedDeviceBackend::isConnected() const { return active()->isConnected(); }
QHostAddress UnifiedDeviceBackend::peerAddress() const { return active()->peerAddress(); }
ScopeDeviceBackend::ConnState UnifiedDeviceBackend::connectionState() const { return active()->connectionState(); }

void UnifiedDeviceBackend::setAutoReconnect(bool enabled) { if (m_network) m_network->setAutoReconnect(enabled); }
void UnifiedDeviceBackend::setReconnectInterval(int ms) { if (m_network) m_network->setReconnectInterval(ms); }
void UnifiedDeviceBackend::setConnectTimeout(int ms) { if (m_network) m_network->setConnectTimeout(ms); }
void UnifiedDeviceBackend::setHandshakeTimeout(int ms) { if (m_network) m_network->setHandshakeTimeout(ms); }
void UnifiedDeviceBackend::setHeartbeatInterval(int ms) { if (m_network) m_network->setHeartbeatInterval(ms); }
void UnifiedDeviceBackend::setDirectInterfaceBindEnabled(bool enabled) { if (m_network) m_network->setDirectInterfaceBindEnabled(enabled); }

bool UnifiedDeviceBackend::supportsTimeSync() const { return active()->supportsTimeSync(); }
bool UnifiedDeviceBackend::supportsAutoForce() const { return active()->supportsAutoForce(); }
bool UnifiedDeviceBackend::supportsForceCapture() const { return active()->supportsForceCapture(); }
bool UnifiedDeviceBackend::supportsLongCapture() const { return active()->supportsLongCapture(); }
bool UnifiedDeviceBackend::supportsHardwareCoupling() const { return active()->supportsHardwareCoupling(); }
bool UnifiedDeviceBackend::supportsExtTrigger() const { return active()->supportsExtTrigger(); }
bool UnifiedDeviceBackend::supportsSmbPreview() const { return active()->supportsSmbPreview(); }
bool UnifiedDeviceBackend::supportsBoardCaps() const { return active()->supportsBoardCaps(); }

void UnifiedDeviceBackend::sendQueryIp() { active()->sendQueryIp(); }
void UnifiedDeviceBackend::sendQueryDeviceInfo() { active()->sendQueryDeviceInfo(); }
void UnifiedDeviceBackend::sendQueryTriggerOptions() { active()->sendQueryTriggerOptions(); }
uint16_t UnifiedDeviceBackend::sendSyncTime(const time_sync_req_t &request) { return active()->sendSyncTime(request); }
uint16_t UnifiedDeviceBackend::sendQueryTimeStatus() { return active()->sendQueryTimeStatus(); }
void UnifiedDeviceBackend::sendSetIp(const ip_config_t &cfg) { active()->sendSetIp(cfg); }
uint16_t UnifiedDeviceBackend::sendQueryBoardCaps() { return active()->sendQueryBoardCaps(); }
uint16_t UnifiedDeviceBackend::sendSelectBoard(uint16_t boardId) { return active()->sendSelectBoard(boardId); }
uint16_t UnifiedDeviceBackend::sendSaveDefaultCfg() { return active()->sendSaveDefaultCfg(); }
uint16_t UnifiedDeviceBackend::sendQueryActiveCfg() { return active()->sendQueryActiveCfg(); }
uint16_t UnifiedDeviceBackend::sendQueryHostTelemetry() { return active()->sendQueryHostTelemetry(); }
uint16_t UnifiedDeviceBackend::sendHostControl(uint8_t action) { return active()->sendHostControl(action); }
uint16_t UnifiedDeviceBackend::sendSetSampleRateHz(uint32_t sampleRateHz) { return active()->sendSetSampleRateHz(sampleRateHz); }
uint16_t UnifiedDeviceBackend::sendSetChFrontend(const ch_frontend_cfg_t &cfg) { return active()->sendSetChFrontend(cfg); }
uint16_t UnifiedDeviceBackend::sendModuleCfg(const module_cfg_t &cfg, bool triggerEvents) { return active()->sendModuleCfg(cfg, triggerEvents); }
uint16_t UnifiedDeviceBackend::sendStartAcq(bool force) { return active()->sendStartAcq(force); }
uint16_t UnifiedDeviceBackend::sendStopAcq() { return active()->sendStopAcq(); }
uint16_t UnifiedDeviceBackend::sendSetChCfg(const ch_cfg_t &cfg) { return active()->sendSetChCfg(cfg); }
uint16_t UnifiedDeviceBackend::sendSetChCoupling(uint32_t acMask) { return active()->sendSetChCoupling(acMask); }
uint16_t UnifiedDeviceBackend::sendSetTrigExt(const trig_ext_cfg_t &cfg) { return active()->sendSetTrigExt(cfg); }
uint16_t UnifiedDeviceBackend::sendSetUploadMask(uint32_t chMask) { return active()->sendSetUploadMask(chMask); }
uint16_t UnifiedDeviceBackend::sendSetSmbPreview(uint32_t previewMask, uint16_t intervalMs, uint16_t maxPoints)
{
    return active()->sendSetSmbPreview(previewMask, intervalMs, maxPoints);
}
uint16_t UnifiedDeviceBackend::sendSoftTrigger() { return active()->sendSoftTrigger(); }
uint16_t UnifiedDeviceBackend::sendForceTrigger(quint32 armId) { return active()->sendForceTrigger(armId); }
uint16_t UnifiedDeviceBackend::sendSaveData(const save_cfg_t &cfg) { return active()->sendSaveData(cfg); }
void UnifiedDeviceBackend::setWaveformReceptionEnabled(bool enabled)
{
    if (m_network) m_network->setWaveformReceptionEnabled(enabled);
    if (m_local) m_local->setWaveformReceptionEnabled(enabled);
}
void UnifiedDeviceBackend::setPreviewReceptionEnabled(bool enabled)
{
    if (m_network) m_network->setPreviewReceptionEnabled(enabled);
    if (m_local) m_local->setPreviewReceptionEnabled(enabled);
}
uint16_t UnifiedDeviceBackend::sendDeleteRecord(uint64_t recordId) { return active()->sendDeleteRecord(recordId); }
void UnifiedDeviceBackend::sendQueryStorage() { active()->sendQueryStorage(); }
void UnifiedDeviceBackend::sendKeepalive() { active()->sendKeepalive(); }
void UnifiedDeviceBackend::sendListRecords(uint64_t afterId, uint16_t maxCnt) { active()->sendListRecords(afterId, maxCnt); }
void UnifiedDeviceBackend::sendDownloadFile(uint64_t recordId, uint32_t fileId, uint64_t offset, uint16_t maxBytes)
{
    active()->sendDownloadFile(recordId, fileId, offset, maxBytes);
}
void UnifiedDeviceBackend::sendTriggerAcq() { active()->sendTriggerAcq(); }

quint64 UnifiedDeviceBackend::totalPackets() const { return active()->totalPackets(); }
quint64 UnifiedDeviceBackend::lostPackets() const { return active()->lostPackets(); }
