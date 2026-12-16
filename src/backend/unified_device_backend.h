#ifndef UNIFIED_DEVICE_BACKEND_H
#define UNIFIED_DEVICE_BACKEND_H

#include "scope_device_backend.h"

class LocalPcieBackend;
class TcpCommManager;
class WaveformModel;

/**
 * @brief 统一双模设备后端代理（同一桌面程序内无缝切换「远程下位机 TCP/IP」与「本机 PCIe 采集卡直连」）。
 *
 * 对上层 MainWindow / AcquisitionController / RecordReplayPanel 完全透明，
 * 避免维护两份功能 98% 重合的桌面独立发行包。
 */
class UnifiedDeviceBackend : public ScopeDeviceBackend
{
    Q_OBJECT
public:
    enum class AccessMode {
        Network = 0,
        LocalPcie = 1
    };
    Q_ENUM(AccessMode)

    explicit UnifiedDeviceBackend(WaveformModel *model,
                                  AccessMode initialMode = AccessMode::Network,
                                  QObject *parent = nullptr);
    ~UnifiedDeviceBackend() override;

    AccessMode accessMode() const { return m_mode; }
    bool setAccessMode(AccessMode mode);

    TcpCommManager *networkBackend() const { return m_network; }
    LocalPcieBackend *localBackend() const { return m_local; }

    // ---- ScopeDeviceBackend 后端形态与本地直连扩展查询 ----
    bool isLocalBackend() const override;
    bool hasLocalHardware() const override;
    QString localStorageRoot() const override;
    void setLocalStorageRoot(const QString &dir) override;
    QString backendStatusText() const override;
    void rescanLocalBoards() override;

    // ---- 连接与会话控制 ----
    void connectToDevice(const QHostAddress &addr, quint16 port = FRAME_DEFAULT_PORT) override;
    void disconnectFromDevice() override;
    void expectPeerRestart(int delayMs = 3000) override;
    bool isConnected() const override;
    QHostAddress peerAddress() const override;
    ConnState connectionState() const override;

    void setAutoReconnect(bool enabled) override;
    void setReconnectInterval(int ms) override;
    void setConnectTimeout(int ms) override;
    void setHandshakeTimeout(int ms) override;
    void setHeartbeatInterval(int ms) override;
    void setDirectInterfaceBindEnabled(bool enabled) override;

    // ---- 能力探测 ----
    bool supportsTimeSync() const override;
    bool supportsAutoForce() const override;
    bool supportsForceCapture() const override;
    bool supportsLongCapture() const override;
    bool supportsHardwareCoupling() const override;
    bool supportsExtTrigger() const override;
    bool supportsSmbPreview() const override;
    bool supportsBoardCaps() const override;

    // ---- 设备查询、配置与采集控制 ----
    void sendQueryIp() override;
    void sendQueryDeviceInfo() override;
    void sendQueryTriggerOptions() override;
    uint16_t sendSyncTime(const time_sync_req_t &request) override;
    uint16_t sendQueryTimeStatus() override;
    void sendSetIp(const ip_config_t &cfg) override;
    uint16_t sendQueryBoardCaps() override;
    uint16_t sendSelectBoard(uint16_t boardId) override;
    uint16_t sendSaveDefaultCfg() override;
    uint16_t sendQueryActiveCfg() override;
    uint16_t sendQueryHostTelemetry() override;
    uint16_t sendHostControl(uint8_t action) override;
    uint16_t sendSetSampleRateHz(uint32_t sampleRateHz) override;
    uint16_t sendSetChFrontend(const ch_frontend_cfg_t &cfg) override;
    uint16_t sendModuleCfg(const module_cfg_t &cfg, bool triggerEvents = false) override;
    uint16_t sendStartAcq(bool force = false) override;
    uint16_t sendStopAcq() override;
    uint16_t sendSetChCfg(const ch_cfg_t &cfg) override;
    uint16_t sendSetChCoupling(uint32_t acMask) override;
    uint16_t sendSetTrigExt(const trig_ext_cfg_t &cfg) override;
    uint16_t sendSetUploadMask(uint32_t chMask) override;
    uint16_t sendSetSmbPreview(uint32_t previewMask, uint16_t intervalMs = 50, uint16_t maxPoints = 8192) override;
    uint16_t sendSoftTrigger() override;
    uint16_t sendForceTrigger(quint32 armId) override;
    uint16_t sendSaveData(const save_cfg_t &cfg) override;
    void setWaveformReceptionEnabled(bool enabled) override;
    void setPreviewReceptionEnabled(bool enabled) override;
    uint16_t sendDeleteRecord(uint64_t recordId) override;
    void sendQueryStorage() override;
    void sendKeepalive() override;
    void sendListRecords(uint64_t afterId, uint16_t maxCnt) override;
    void sendDownloadFile(uint64_t recordId, uint32_t fileId,
                          uint64_t offset, uint16_t maxBytes) override;
    void sendTriggerAcq() override;

    // ---- 传输统计 ----
    quint64 totalPackets() const override;
    quint64 lostPackets() const override;

signals:
    void accessModeChanged(UnifiedDeviceBackend::AccessMode mode);

private:
    ScopeDeviceBackend *active() const;
    void wireBackendSignals(ScopeDeviceBackend *child, AccessMode childMode);

    AccessMode m_mode = AccessMode::Network;
    TcpCommManager *m_network = nullptr;
    LocalPcieBackend *m_local = nullptr;
};

#endif // UNIFIED_DEVICE_BACKEND_H
