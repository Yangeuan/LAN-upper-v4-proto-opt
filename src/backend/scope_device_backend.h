#ifndef SCOPE_DEVICE_BACKEND_H
#define SCOPE_DEVICE_BACKEND_H

#include <QByteArray>
#include <QHostAddress>
#include <QObject>
#include <QString>
#include <QVector>

#include "frame_def.h"

/**
 * @brief 设备采集与控制后端抽象接口（网络版 TcpCommManager 与本地直连版 LocalPcieBackend 共用）。
 *
 * 上层 MainWindow / AcquisitionController / RecordReplayPanel 仅依赖此接口与信号，
 * 从而让桌面核心（波形、测量、FFT、百 GB 协议解码、7×24h 异常监控、v2 回放）在网络版与本地版间 100% 复用。
 */
class ScopeDeviceBackend : public QObject
{
    Q_OBJECT
public:
    enum ConnState {
        Disconnected = 0,
        Connecting,
        Connected,
        Reconnecting
    };
    Q_ENUM(ConnState)

    explicit ScopeDeviceBackend(QObject *parent = nullptr);
    ~ScopeDeviceBackend() override = default;

    // ---- 后端形态与本地直连扩展查询 ----
    virtual bool isLocalBackend() const { return false; }
    virtual bool hasLocalHardware() const { return false; }
    virtual QString localStorageRoot() const { return {}; }
    virtual void setLocalStorageRoot(const QString &dir) { Q_UNUSED(dir); }
    virtual QString backendStatusText() const { return {}; }
    virtual void rescanLocalBoards() {}

    // ---- 连接与会话控制 ----
    virtual void connectToDevice(const QHostAddress &addr, quint16 port = FRAME_DEFAULT_PORT) = 0;
    virtual void disconnectFromDevice() = 0;
    virtual void expectPeerRestart(int delayMs = 3000) { Q_UNUSED(delayMs); }
    virtual bool isConnected() const = 0;
    virtual QHostAddress peerAddress() const { return QHostAddress(); }
    virtual ConnState connectionState() const = 0;

    virtual void setAutoReconnect(bool enabled) { Q_UNUSED(enabled); }
    virtual void setReconnectInterval(int ms) { Q_UNUSED(ms); }
    virtual void setConnectTimeout(int ms) { Q_UNUSED(ms); }
    virtual void setHandshakeTimeout(int ms) { Q_UNUSED(ms); }
    virtual void setHeartbeatInterval(int ms) { Q_UNUSED(ms); }
    virtual void setDirectInterfaceBindEnabled(bool enabled) { Q_UNUSED(enabled); }

    // ---- 能力探测 ----
    virtual bool supportsTimeSync() const { return false; }
    virtual bool supportsAutoForce() const { return false; }
    virtual bool supportsForceCapture() const { return false; }
    virtual bool supportsLongCapture() const { return false; }
    virtual bool supportsHardwareCoupling() const { return false; }
    virtual bool supportsExtTrigger() const { return false; }
    virtual bool supportsSmbPreview() const { return false; }
    virtual bool supportsBoardCaps() const { return false; }

    static qint64 currentUtcEpochNs();

    // ---- 设备查询、配置与采集控制 ----
    virtual void sendQueryIp() {}
    virtual void sendQueryDeviceInfo() {}
    virtual void sendQueryTriggerOptions() {}
    virtual uint16_t sendSyncTime(const time_sync_req_t &request) { Q_UNUSED(request); return 0; }
    virtual uint16_t sendQueryTimeStatus() { return 0; }
    virtual void sendSetIp(const ip_config_t &cfg) { Q_UNUSED(cfg); }
    virtual uint16_t sendQueryBoardCaps() { return 0; }
    virtual uint16_t sendSelectBoard(uint16_t boardId) { Q_UNUSED(boardId); return 0; }
    virtual uint16_t sendSaveDefaultCfg() { return 0; }
    virtual uint16_t sendQueryActiveCfg() { return 0; }
    virtual uint16_t sendQueryHostTelemetry() { return 0; }
    virtual uint16_t sendHostControl(uint8_t action) { Q_UNUSED(action); return 0; }
    virtual uint16_t sendSetSampleRateHz(uint32_t sampleRateHz) = 0;
    virtual uint16_t sendSetChFrontend(const ch_frontend_cfg_t &cfg) = 0;
    virtual uint16_t sendModuleCfg(const module_cfg_t &cfg, bool triggerEvents = false) = 0;
    virtual uint16_t sendStartAcq(bool force = false) = 0;
    virtual uint16_t sendStopAcq() = 0;
    virtual uint16_t sendSetChCfg(const ch_cfg_t &cfg) = 0;
    virtual uint16_t sendSetChCoupling(uint32_t acMask) = 0;
    virtual uint16_t sendSetTrigExt(const trig_ext_cfg_t &cfg) = 0;
    virtual uint16_t sendSetUploadMask(uint32_t chMask) = 0;
    virtual uint16_t sendSetSmbPreview(uint32_t previewMask, uint16_t intervalMs = 50, uint16_t maxPoints = 8192) = 0;
    virtual uint16_t sendSoftTrigger() = 0;
    virtual uint16_t sendForceTrigger(quint32 armId) = 0;
    virtual uint16_t sendSaveData(const save_cfg_t &cfg) = 0;
    virtual void setWaveformReceptionEnabled(bool enabled) = 0;
    virtual void setPreviewReceptionEnabled(bool enabled) = 0;
    virtual uint16_t sendDeleteRecord(uint64_t recordId) = 0;
    virtual void sendQueryStorage() {}
    virtual void sendKeepalive() {}
    virtual void sendListRecords(uint64_t afterId, uint16_t maxCnt) { Q_UNUSED(afterId); Q_UNUSED(maxCnt); }
    virtual void sendDownloadFile(uint64_t recordId, uint32_t fileId,
                                  uint64_t offset, uint16_t maxBytes)
    {
        Q_UNUSED(recordId); Q_UNUSED(fileId); Q_UNUSED(offset); Q_UNUSED(maxBytes);
    }
    virtual void sendTriggerAcq() {}

    // ---- 传输统计 ----
    virtual quint64 totalPackets() const { return 0; }
    virtual quint64 lostPackets() const { return 0; }

signals:
    void uploadArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                       uint16_t pointCount);
    void previewDataArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                            uint16_t decim, uint16_t pointCount, uint8_t flags,
                            uint8_t triggerEvent);

    void queryIpResponded(const ip_config_t &cfg);
    void deviceInfoResponded(const device_info_t &info);
    void boardCapsResponded(const board_caps_t &caps);
    void activeCfgResponded(const active_cfg_resp_t &cfg);
    void hostTelemetryResponded(const host_telemetry_t &telemetry);
    void hostControlResponded(uint8_t action, int32_t status);
    void timeSyncResponded(time_sync_resp_t response, qint64 received);
    void timeStatusResponded(time_status_t status);
    void triggerOptionsChanged();
    void startAcqResponded(uint64_t recordId);
    void storageInfoResponded(const storage_info_t &info);
    void recordsListResponded(const QVector<record_ref_t> &records);
    void commandFailed(uint16_t seq, int32_t status);

    void triggeredAcqCompleted(uint64_t recordId);
    void triggerRoundPublished(quint64 recordId, quint32 round);
    void triggerEventReceived(quint32 armId, quint8 event);
    void recordStatsReceived(const record_stats_t &stats);

    void connected();
    void disconnected();
    void connectionStateChanged(ScopeDeviceBackend::ConnState state);
    void errorOccurred(const QString &msg);

    void commandResponse(uint8_t cmd, uint16_t seq, const QByteArray &payload);
};

Q_DECLARE_METATYPE(board_caps_t)
Q_DECLARE_METATYPE(active_cfg_resp_t)
Q_DECLARE_METATYPE(host_telemetry_t)

#endif // SCOPE_DEVICE_BACKEND_H
