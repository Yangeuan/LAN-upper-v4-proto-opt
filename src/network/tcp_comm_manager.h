#ifndef TCP_COMM_MANAGER_H
#define TCP_COMM_MANAGER_H

#include <QObject>
#include <QTcpSocket>
#include <QHostAddress>
#include <QElapsedTimer>
#include <QTimer>
#include <QMap>
#include <deque>
#include <QPointer>
#include "frame_def.h"
#include "scope_device_backend.h"
#include "waveformmodel.h"

/**
 * @brief 基于TCP单端口的通信管理器（命令 + 数据共用端口 9000）
 *
 * 功能：
 *   1. 单 socket 收发命令与数据帧
 *   2. 内置自动重连：断线后每隔 reconnectIntervalMs 尝试重连
 *   3. 连接状态通过 connected() / disconnected() / connectionStateChanged() 信号通知上层
 */
class TcpCommManager : public ScopeDeviceBackend
{
    Q_OBJECT
public:
    explicit TcpCommManager(WaveformModel *model, QObject *parent = nullptr);
    ~TcpCommManager() override;

    // ---- 连接控制 ----
    /// 连接到设备（单端口）。started 后自动管理重连。
    void connectToDevice(const QHostAddress &addr, quint16 port = FRAME_DEFAULT_PORT) override;
    void disconnectFromDevice() override;
    void expectPeerRestart(int delayMs = 3000) override;
    bool isConnected() const override { return m_state == Connected; }
    QHostAddress peerAddress() const override { return isConnected() && m_socket ? m_socket->peerAddress() : QHostAddress(); }
    ConnState connectionState() const override { return m_state; }

    /// 设置自动重连参数
    void setAutoReconnect(bool enabled) override { m_autoReconnect = enabled; }
    void setReconnectInterval(int ms) override { m_reconnectIntervalMs = ms; }
    void setConnectTimeout(int ms) override { m_connectTimeoutMs = qMax(500, ms); }
    void setHandshakeTimeout(int ms) override { m_handshakeTimeoutMs = qMax(300, ms); }
    void setHeartbeatInterval(int ms) override { m_heartbeatIntervalMs = qMax(500, ms); m_heartbeatTimer.setInterval(m_heartbeatIntervalMs); }
    void setDirectInterfaceBindEnabled(bool enabled) override { m_directInterfaceBind = enabled; }

    // ---- 发送命令（异步，通过信号返回结果）----
    void sendQueryIp() override;
    void sendQueryDeviceInfo() override;
    void sendQueryTriggerOptions() override;
    bool supportsTimeSync() const override { return m_supportsTimeSync; }
    static qint64 currentUtcEpochNs();
    uint16_t sendSyncTime(const time_sync_req_t &request) override;
    uint16_t sendQueryTimeStatus() override;
    bool supportsAutoForce() const override { return m_supportsAutoForce; }
    bool supportsForceCapture() const override { return m_supportsForceCapture; }
    bool supportsLongCapture() const override { return m_supportsLongCapture; }
    bool supportsHardwareCoupling() const override { return m_supportsHardwareCoupling; }
    bool supportsExtTrigger() const override { return m_supportsExtTrigger; }
    bool supportsSmbPreview() const override { return m_supportsSmbPreview; }
    bool supportsBoardCaps() const override { return m_supportsBoardCaps; }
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
    void setWaveformReceptionEnabled(bool enabled) override { m_waveformEnabled = enabled; }
    void setPreviewReceptionEnabled(bool enabled) override { m_previewEnabled = enabled; }
    uint16_t sendDeleteRecord(uint64_t recordId) override;
    void sendQueryStorage() override;
    void sendKeepalive() override;
    void sendListRecords(uint64_t afterId, uint16_t maxCnt) override;
    void sendDownloadFile(uint64_t recordId, uint32_t fileId,
                          uint64_t offset, uint16_t maxBytes) override;
    void sendTriggerAcq() override;

    uint16_t nextSeq();
    void sendCommand(const QByteArray &frame);

    // ---- 统计 ----
    quint64 totalPackets() const override { return m_totalPackets; }
    quint64 lostPackets() const override { return m_lostPackets; }

private slots:
    void onSocketConnected();
    void onSocketReadyRead();
    void onSocketDisconnected();
    void onSocketError(QAbstractSocket::SocketError socketError);
    void onReconnectTimer();
    void onConnectTimeout();
    void onHeartbeatTimer();
    void onCmdTimeout();

private:
    // 帧构建/解析
    QByteArray buildFrame(uint8_t cmd, const void *payload, uint16_t payloadLen);
    uint16_t sendRequest(uint8_t cmd, const void *payload = nullptr, uint16_t len = 0, int timeoutMs = 2000);
    bool sendFrame(const QByteArray &frame);

    // 套接字生命周期与直连选口
    void destroySocket();
    void createSocket();
    void startSocketConnect(ConnState pendingState);
    void beginProtocolHandshake();
    void handleLinkFailure(const QString &reason, bool quiet = false);
    static QHostAddress findDirectLocalAddress(const QHostAddress &targetAddr);

    // 解析接收缓冲区
    void processRxBuffer();
    void readSocketBatch();

    // 处理不同类型的帧
    bool handleDataUpload(const frame_header_t &hdr, const char *payload, int length,
                          uint32_t *outMask = nullptr, uint64_t *outFirstPoint = nullptr,
                          uint64_t *outTotalPoints = nullptr, uint16_t *outPointCount = nullptr);
    void handlePreviewData(const frame_header_t &hdr, const char *payload, int length);
    void handleStatusResp(const frame_header_t &hdr, const QByteArray &payload);
    void handleCommandResponse(const frame_header_t &hdr, const QByteArray &payload);

    // 命令队列管理
    void enqueueCmd(uint8_t cmd, uint16_t seq, int timeoutMs = 2000);
    void dequeueCmd(uint16_t seq);
    void clearPendingCmds();
    bool hasPendingCmd(uint8_t cmd) const;

    // 状态切换
    void setState(ConnState s);

    // 尝试重连
    void tryReconnect();

    QPointer<QTcpSocket> m_socket;
    QByteArray m_rxBuffer;
    int m_rxLen = 0;
    QTimer m_rxTimer;
    QTimer m_cmdTimeoutTimer;
    QTimer m_connectTimer;
    QTimer m_heartbeatTimer;
    QElapsedTimer m_cmdClock;
    QElapsedTimer m_lastRxClock;

    WaveformModel *m_model;

    // 连接参数（记住上次连接的地址，用于重连）
    QHostAddress m_targetAddr;
    quint16      m_targetPort = FRAME_DEFAULT_PORT;

    // 自动重连与链路保活
    bool   m_autoReconnect = true;
    bool   m_directInterfaceBind = true;
    int    m_reconnectIntervalMs = 3000;   // 每 3 秒尝试重连
    int    m_connectTimeoutMs = 3500;      // 单次 TCP 建连超时
    int    m_handshakeTimeoutMs = 2000;    // 应用层协议握手确认超时
    int    m_heartbeatIntervalMs = 2500;   // 空闲/静默心跳探测周期
    QTimer *m_reconnectTimer = nullptr;

    // 连接状态
    ConnState m_state = Disconnected;
    bool m_handshakePending = false;
    uint16_t m_handshakeSeq = 0;
    bool m_supportsTimeSync = false;
    bool m_supportsAutoForce = false;
    bool m_supportsForceCapture = false;
    bool m_supportsLongCapture = false;
    bool m_supportsHardwareCoupling = false;
    bool m_supportsExtTrigger = false;
    bool m_supportsSmbPreview = false;
    bool m_supportsBoardCaps = false;

    // 命令队列
    struct PendingCmd {
        uint16_t seq;
        uint8_t  cmd;
        qint64   deadlineMs;
    };
    std::deque<PendingCmd> m_pendingCmds;
    uint16_t m_seqCounter = 0;
    uint16_t m_pendingHostControlSeq = 0;
    uint8_t  m_pendingHostControlAction = 0;

    // 丢帧检测
    uint16_t m_expectedUploadSeq = 0;
    bool    m_haveExpectedSeq = false;
    bool    m_waveformEnabled = false;
    bool    m_previewEnabled = false;
    bool    m_processingRx = false;
    bool    m_rxPending = false;
    quint64 m_rxEpoch = 0;
    int     m_keepaliveTimeouts = 0;
    int     m_consecutiveTimeouts = 0;
    quint64 m_totalPackets = 0;
    quint64 m_lostPackets = 0;
};

#endif // TCP_COMM_MANAGER_H
