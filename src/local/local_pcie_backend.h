#ifndef LOCAL_PCIE_BACKEND_H
#define LOCAL_PCIE_BACKEND_H

#include "local_v2_recorder.h"
#include "pcie_driver_loader.h"
#include "scope_device_backend.h"

#include <QMutex>
#include <QStringList>
#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

class WaveformModel;

/**
 * @brief Windows / Linux 本机直连 PCIe 采集后端（同时支持高速 4 路与低速 32 路）。
 *
 * 通过 QLibrary 运行时动态加载 WDOSC.dll / libWDOSC.so 与 WDDAQ2.dll / libWDDAQ2.so，
 * 启动自动探测全部本地板卡；未检测到板卡时自动进入离线回放与分析模式。
 */
class LocalPcieBackend : public ScopeDeviceBackend
{
    Q_OBJECT
public:
    explicit LocalPcieBackend(WaveformModel *model, QObject *parent = nullptr);
    ~LocalPcieBackend() override;

    // 单元测试注入自定义板卡探测函数（无需物理 PCIe 板卡即可回归全链路）
    void setCustomBoardProbe(std::function<LocalBoardProbeResult()> probeFn);

    // ---- ScopeDeviceBackend 扩展查询 ----
    bool isLocalBackend() const override { return true; }
    bool hasLocalHardware() const override { return !m_boards.empty(); }
    QString localStorageRoot() const override { return m_storageRoot; }
    void setLocalStorageRoot(const QString &dir) override;
    QString backendStatusText() const override { return m_statusText; }
    QStringList probeDiagnostics() const { return m_probeDiagnostics; }
    void rescanLocalBoards() override;

    // ---- 连接与会话控制 ----
    void connectToDevice(const QHostAddress &addr, quint16 port = FRAME_DEFAULT_PORT) override;
    void disconnectFromDevice() override;
    bool isConnected() const override { return m_state == Connected; }
    QHostAddress peerAddress() const override { return QHostAddress::LocalHost; }
    ConnState connectionState() const override { return m_state; }

    // ---- 能力探测 ----
    bool supportsTimeSync() const override { return false; }
    bool supportsAutoForce() const override { return true; }
    bool supportsForceCapture() const override { return true; }
    bool supportsLongCapture() const override { return true; }
    bool supportsHardwareCoupling() const override;
    bool supportsExtTrigger() const override { return true; }
    bool supportsSmbPreview() const override { return true; }
    bool supportsBoardCaps() const override { return true; }

    // ---- 设备查询、配置与采集控制 ----
    void sendQueryDeviceInfo() override;
    void sendQueryTriggerOptions() override;
    uint16_t sendQueryBoardCaps() override;
    uint16_t sendSelectBoard(uint16_t boardId) override;
    uint16_t sendSaveDefaultCfg() override;
    uint16_t sendQueryActiveCfg() override;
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
    void setWaveformReceptionEnabled(bool enabled) override { m_waveformEnabled.store(enabled); }
    void setPreviewReceptionEnabled(bool enabled) override { m_previewEnabled.store(enabled); }
    uint16_t sendDeleteRecord(uint64_t recordId) override;

    quint64 totalPackets() const override { return m_totalPackets.load(); }
    quint64 lostPackets() const override { return 0; }

private:
    uint16_t nextSeq();
    void setState(ConnState s);
    ILocalBoardDriver *activeBoard() const;
    uint32_t availableBoardsMask() const;
    board_caps_t buildActiveBoardCaps() const;
    void initDefaultConfigForActiveBoard();
    void postStatusResponse(uint8_t cmd, uint16_t seq, int32_t status);
    void stopWorkerLocked();
    void acquisitionWorkerLoop(bool forceOnStart, uint64_t recordId, uint8_t saveMode);
    void deliverPlanarToModel(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                              std::vector<int16_t> &&planar, uint32_t pointsPerCh,
                              bool isPreview, uint16_t decim, uint8_t previewFlags,
                              uint8_t triggerEvent, uint64_t sessionEpoch);
    LocalRecordOpenConfig buildRecorderConfig(uint8_t saveMode) const;

    WaveformModel *m_model = nullptr;
    std::function<LocalBoardProbeResult()> m_customProbe;
    std::vector<std::unique_ptr<ILocalBoardDriver>> m_boards;
    int m_activeBoardIdx = -1;
    QStringList m_probeDiagnostics;
    QString m_statusText;
    QString m_storageRoot;

    ConnState m_state = Disconnected;
    uint16_t m_seqCounter = 0;

    mutable QMutex m_cfgMutex;
    LocalAcqConfig m_cfg{};
    uint32_t m_uploadMask = 0x1u;
    uint32_t m_previewMask = 0x1u;
    uint16_t m_previewIntervalMs = 50u;
    uint16_t m_previewMaxPoints = 8192u;
    uint8_t  m_saveMode = FRAME_SAVE_OFF;
    bool     m_triggerEventsEnabled = false;

    std::atomic<bool> m_waveformEnabled{false};
    std::atomic<bool> m_previewEnabled{false};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_softTriggerRequested{false};
    std::atomic<bool> m_forceTriggerRequested{false};
    std::atomic<uint32_t> m_armIdCounter{0};
    std::atomic<uint64_t> m_sessionEpoch{0};
    std::atomic<uint64_t> m_totalPackets{0};
    std::atomic<uint64_t> m_activeRecordId{0};

    std::thread m_worker;
    LocalV2Recorder m_recorder;
};

#endif // LOCAL_PCIE_BACKEND_H
