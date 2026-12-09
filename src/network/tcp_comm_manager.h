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
#include "waveformmodel.h"

/**
 * @brief 基于TCP单端口的通信管理器（命令 + 数据共用端口 9000）
 *
 * 功能：
 *   1. 单 socket 收发命令与数据帧
 *   2. 内置自动重连：断线后每隔 reconnectIntervalMs 尝试重连
 *   3. 连接状态通过 connected() / disconnected() / connectionStateChanged() 信号通知上层
 */
class TcpCommManager : public QObject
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

    explicit TcpCommManager(WaveformModel *model, QObject *parent = nullptr);
    ~TcpCommManager() override;

    // ---- 连接控制 ----
    /// 连接到设备（单端口）。started 后自动管理重连。
    void connectToDevice(const QHostAddress &addr, quint16 port = FRAME_DEFAULT_PORT);
    void disconnectFromDevice();
    void expectPeerRestart(int delayMs = 3000);
    bool isConnected() const { return m_state == Connected; }
    QHostAddress peerAddress() const { return isConnected() && m_socket ? m_socket->peerAddress() : QHostAddress(); }
    ConnState connectionState() const { return m_state; }

    /// 设置自动重连参数
    void setAutoReconnect(bool enabled) { m_autoReconnect = enabled; }
    void setReconnectInterval(int ms) { m_reconnectIntervalMs = ms; }
    void setConnectTimeout(int ms) { m_connectTimeoutMs = qMax(500, ms); }
    void setHandshakeTimeout(int ms) { m_handshakeTimeoutMs = qMax(300, ms); }
    void setHeartbeatInterval(int ms) { m_heartbeatIntervalMs = qMax(500, ms); m_heartbeatTimer.setInterval(m_heartbeatIntervalMs); }
    void setDirectInterfaceBindEnabled(bool enabled) { m_directInterfaceBind = enabled; }

    // ---- 发送命令（异步，通过信号返回结果）----
    void sendQueryIp();
    void sendQueryDeviceInfo();
    void sendQueryTriggerOptions();
    bool supportsTimeSync() const { return m_supportsTimeSync; }
    static qint64 currentUtcEpochNs();
    uint16_t sendSyncTime(const time_sync_req_t &request);
    uint16_t sendQueryTimeStatus();
    bool supportsAutoForce() const { return m_supportsAutoForce; }
    bool supportsForceCapture() const { return m_supportsForceCapture; }
    bool supportsLongCapture() const { return m_supportsLongCapture; }
    bool supportsHardwareCoupling() const { return m_supportsHardwareCoupling; }
    bool supportsExtTrigger() const { return m_supportsExtTrigger; }
    bool supportsSmbPreview() const { return m_supportsSmbPreview; }
    bool supportsBoardCaps() const { return m_supportsBoardCaps; }
    void sendSetIp(const ip_config_t &cfg);
    uint16_t sendQueryBoardCaps();
    uint16_t sendSelectBoard(uint16_t boardId);
    uint16_t sendSaveDefaultCfg();
    uint16_t sendQueryActiveCfg();
    uint16_t sendQueryHostTelemetry();
    uint16_t sendHostControl(uint8_t action);
    uint16_t sendSetSampleRateHz(uint32_t sampleRateHz);
    uint16_t sendSetChFrontend(const ch_frontend_cfg_t &cfg);
    uint16_t sendModuleCfg(const module_cfg_t &cfg, bool triggerEvents = false);
    uint16_t sendStartAcq(bool force = false);
    uint16_t sendStopAcq();
    uint16_t sendSetChCfg(const ch_cfg_t &cfg);
    uint16_t sendSetChCoupling(uint32_t acMask);
    uint16_t sendSetTrigExt(const trig_ext_cfg_t &cfg);
    uint16_t sendSetUploadMask(uint32_t chMask);
    uint16_t sendSetSmbPreview(uint32_t previewMask, uint16_t intervalMs = 50, uint16_t maxPoints = 8192);
    uint16_t sendSoftTrigger();
    uint16_t sendForceTrigger(quint32 armId);
    uint16_t sendSaveData(const save_cfg_t &cfg);
    void setWaveformReceptionEnabled(bool enabled) { m_waveformEnabled = enabled; }
    void setPreviewReceptionEnabled(bool enabled) { m_previewEnabled = enabled; }
    uint16_t sendDeleteRecord(uint64_t recordId);
    void sendQueryStorage();
    void sendKeepalive();
    void sendListRecords(uint64_t afterId, uint16_t maxCnt);
    void sendDownloadFile(uint64_t recordId, uint32_t fileId,
                          uint64_t offset, uint16_t maxBytes);
    void sendTriggerAcq();

    uint16_t nextSeq();
    void sendCommand(const QByteArray &frame);

    // ---- 统计 ----
    quint64 totalPackets() const { return m_totalPackets; }
    quint64 lostPackets() const { return m_lostPackets; }

signals:
    // 数据上传到达
    void uploadArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                      uint16_t pointCount);
    void previewDataArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                            uint16_t decim, uint16_t pointCount, uint8_t flags,
                            uint8_t triggerEvent);

    // 命令应答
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

    // 触发采集完成通知
    void triggeredAcqCompleted(uint64_t recordId);
    void triggerRoundPublished(quint64 recordId, quint32 round);
    void triggerEventReceived(quint32 armId, quint8 event);
    void recordStatsReceived(const record_stats_t &stats);

    // 连接状态
    void connected();
    void disconnected();
    void connectionStateChanged(ConnState state);
    void errorOccurred(const QString &msg);

    // 通用命令响应
    void commandResponse(uint8_t cmd, uint16_t seq, const QByteArray &payload);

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

Q_DECLARE_METATYPE(board_caps_t)
Q_DECLARE_METATYPE(active_cfg_resp_t)
Q_DECLARE_METATYPE(host_telemetry_t)

#endif // TCP_COMM_MANAGER_H
