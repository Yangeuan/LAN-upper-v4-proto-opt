#include <chrono>
#include "tcp_comm_manager.h"
#include <QtEndian>
#include <algorithm>
#include <cstring>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QPointer>
#include <QDebug>
#include <QNetworkProxy>
#include <QtAlgorithms>
#include <vector>

#ifdef Q_OS_WIN
#include <winsock2.h>
#include <mstcpip.h>
#endif

namespace {
constexpr int kReceiveBatchBytes = 512 * 1024;
constexpr int kRxBufferCapacity  = 2 * 1024 * 1024;
}

TcpCommManager::TcpCommManager(WaveformModel *model, QObject *parent)
    : ScopeDeviceBackend(parent), m_model(model)
{
    qRegisterMetaType<board_caps_t>("board_caps_t");
    qRegisterMetaType<active_cfg_resp_t>("active_cfg_resp_t");
    qRegisterMetaType<host_telemetry_t>("host_telemetry_t");
    m_rxBuffer.resize(kRxBufferCapacity);
    m_rxLen = 0;
    m_cmdClock.start();
    m_cmdTimeoutTimer.setInterval(100);
    connect(&m_cmdTimeoutTimer, &QTimer::timeout, this, &TcpCommManager::onCmdTimeout);

    m_rxTimer.setSingleShot(true);
    connect(&m_rxTimer, &QTimer::timeout, this, &TcpCommManager::readSocketBatch);

    m_connectTimer.setSingleShot(true);
    connect(&m_connectTimer, &QTimer::timeout, this, &TcpCommManager::onConnectTimeout);

    m_heartbeatTimer.setInterval(m_heartbeatIntervalMs);
    connect(&m_heartbeatTimer, &QTimer::timeout, this, &TcpCommManager::onHeartbeatTimer);

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, &TcpCommManager::onReconnectTimer);
}

TcpCommManager::~TcpCommManager()
{
    m_autoReconnect = false;
    if (m_reconnectTimer) m_reconnectTimer->stop();
    destroySocket();
}

// ============================================================================
// 连接控制与套接字生命周期
// ============================================================================
QHostAddress TcpCommManager::findDirectLocalAddress(const QHostAddress &targetAddr)
{
    if (targetAddr.isNull() ||
        targetAddr.protocol() != QAbstractSocket::IPv4Protocol ||
        targetAddr.isLoopback()) {
        return QHostAddress();
    }

    const quint32 targetIp = targetAddr.toIPv4Address();
    const bool targetIsLinkLocal = ((targetIp & 0xFFFF0000u) == 0xA9FE0000u);
    QHostAddress bestAddr;
    int bestPrefix = -1;

    const QList<QNetworkInterface> ifaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &iface : ifaces) {
        const auto flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning))
            continue;
        if ((flags & QNetworkInterface::IsLoopBack) || (flags & QNetworkInterface::IsPointToPoint))
            continue;

        const QList<QNetworkAddressEntry> entries = iface.addressEntries();
        for (const QNetworkAddressEntry &entry : entries) {
            const QHostAddress localIp = entry.ip();
            if (localIp.protocol() != QAbstractSocket::IPv4Protocol || localIp.isLoopback())
                continue;
            const quint32 localU32 = localIp.toIPv4Address();
            if (localU32 == targetIp)
                continue;
            // 跳过 RFC 2544 / Clash TUN 虚拟网段 (198.18.0.0/15) 与非目标链路本地网段
            if ((localU32 & 0xFFFE0000u) == 0xC6120000u)
                continue;
            if (!targetIsLinkLocal && (localU32 & 0xFFFF0000u) == 0xA9FE0000u)
                continue;

            const int prefix = entry.prefixLength();
            if (prefix < 8 || prefix > 30)
                continue;
            const quint32 mask = ~0u << (32 - prefix);
            if ((targetIp & mask) == (localU32 & mask) && prefix > bestPrefix) {
                bestPrefix = prefix;
                bestAddr = localIp;
            }
        }
    }
    return bestAddr;
}

void TcpCommManager::destroySocket()
{
    m_connectTimer.stop();
    m_heartbeatTimer.stop();
    m_rxTimer.stop();
    m_rxLen = 0;
    m_handshakePending = false;
    m_handshakeSeq = 0;
    clearPendingCmds();
    ++m_rxEpoch;
    m_keepaliveTimeouts = 0;
    m_consecutiveTimeouts = 0;
    m_haveExpectedSeq = false;
    m_lastRxClock.invalidate();

    if (!m_socket.isNull()) {
        QTcpSocket *oldSock = m_socket.data();
        m_socket = nullptr;
        oldSock->disconnect(this);
        oldSock->abort();
        oldSock->deleteLater();
    }
}

void TcpCommManager::createSocket()
{
    destroySocket();
    m_socket = new QTcpSocket(this);
    // The board protocol uses a direct TCP socket, including on PCs with an HTTP proxy.
    m_socket->setProxy(QNetworkProxy::NoProxy);
    m_socket->setReadBufferSize(4 * kReceiveBatchBytes);

    connect(m_socket, &QTcpSocket::connected,
            this, &TcpCommManager::onSocketConnected);
    connect(m_socket, &QTcpSocket::readyRead,
            this, &TcpCommManager::onSocketReadyRead);
    connect(m_socket, &QTcpSocket::disconnected,
            this, &TcpCommManager::onSocketDisconnected);
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    connect(m_socket, &QAbstractSocket::errorOccurred,
#else
    connect(m_socket, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::error),
#endif
            this, &TcpCommManager::onSocketError);
}

void TcpCommManager::startSocketConnect(ConnState pendingState)
{
    m_reconnectTimer->stop();
    createSocket();
    setState(pendingState);

    if (m_directInterfaceBind) {
        const QHostAddress localAddr = findDirectLocalAddress(m_targetAddr);
        if (!localAddr.isNull()) {
            if (!m_socket->bind(localAddr, 0)) {
                qWarning().noquote() << QStringLiteral("[NET] bind direct NIC %1 failed (%2), falling back to OS routing")
                                            .arg(localAddr.toString(), m_socket->errorString());
            } else {
                qInfo().noquote() << QStringLiteral("[NET] direct LAN bind %1 -> %2:%3")
                                         .arg(localAddr.toString(), m_targetAddr.toString()).arg(m_targetPort);
            }
        }
    }

    m_connectTimer.start(m_connectTimeoutMs);
    m_socket->connectToHost(m_targetAddr, m_targetPort);
}

void TcpCommManager::beginProtocolHandshake()
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState) {
        handleLinkFailure(QStringLiteral("设备握手前连接已断开"), m_state == Reconnecting);
        return;
    }
    m_handshakePending = true;
    const QByteArray frame = buildFrame(CMD_KEEPALIVE, nullptr, 0);
    m_handshakeSeq = qFromLittleEndian<quint16>(frame.constData() + 4);
    enqueueCmd(CMD_KEEPALIVE, m_handshakeSeq, m_handshakeTimeoutMs);
    m_connectTimer.start(m_handshakeTimeoutMs + 300);
    if (!sendFrame(frame)) {
        handleLinkFailure(QStringLiteral("设备协议握手发送失败"), m_state == Reconnecting);
    }
}

void TcpCommManager::handleLinkFailure(const QString &reason, bool quiet)
{
    const bool wasConnected = (m_state == Connected);
    destroySocket();

    if (!reason.isEmpty() && (!quiet || wasConnected)) {
        emit errorOccurred(reason);
    }

    if (m_autoReconnect && !m_targetAddr.isNull()) {
        setState(Reconnecting);
        if (!m_reconnectTimer->isActive()) {
            m_reconnectTimer->start(m_reconnectIntervalMs);
        }
    } else {
        setState(Disconnected);
    }
}

void TcpCommManager::connectToDevice(const QHostAddress &addr, quint16 port)
{
    m_targetAddr = addr;
    m_targetPort = port;
    m_autoReconnect = true;
    startSocketConnect(Connecting);
}

void TcpCommManager::disconnectFromDevice()
{
    m_autoReconnect = false;
    m_reconnectTimer->stop();
    destroySocket();
    setState(Disconnected);
}

void TcpCommManager::expectPeerRestart(int delayMs)
{
    if (m_state == Disconnected || m_targetAddr.isNull()) return;
    m_autoReconnect = true;
    m_rxTimer.stop();
    destroySocket();
    setState(Reconnecting);
    if (m_reconnectTimer)
        m_reconnectTimer->start(qMax(500, delayMs));
}

void TcpCommManager::setState(ConnState s)
{
    if (m_state == s) return;
    const ConnState previous = m_state;
    m_state = s;
    m_supportsTimeSync = false;
    m_supportsAutoForce = false;
    m_supportsForceCapture = false;
    m_supportsLongCapture = false;
    m_supportsHardwareCoupling = false;
    m_supportsExtTrigger = false;
    m_supportsSmbPreview = false;
    m_supportsBoardCaps = false;
    emit connectionStateChanged(s);
    if (previous == Connected && s != Connected) emit disconnected();
    if (s == Connected) emit connected();
}

void TcpCommManager::tryReconnect()
{
    if (!m_autoReconnect) return;
    if (m_targetAddr.isNull()) return;
    startSocketConnect(Reconnecting);
}

// ============================================================================
// Socket 事件
// ============================================================================
void TcpCommManager::onSocketConnected()
{
    if (sender() != m_socket.data() || !m_socket ||
        m_state == Disconnected || m_state == Connected) {
        return;
    }

    m_reconnectTimer->stop();
    m_rxTimer.stop();
    m_rxLen = 0;
    clearPendingCmds();
    ++m_rxEpoch;
    m_keepaliveTimeouts = 0;
    m_consecutiveTimeouts = 0;
    m_haveExpectedSeq = false;
    m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    m_socket->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
    m_socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 4 * 1024 * 1024);
#if defined(Q_OS_WIN) && defined(SIO_KEEPALIVE_VALS)
    {
        const qintptr sd = m_socket->socketDescriptor();
        if (sd != -1) {
            tcp_keepalive ka{};
            ka.onoff = 1;
            ka.keepalivetime = 5000;
            ka.keepaliveinterval = 2000;
            DWORD bytesRet = 0;
            ::WSAIoctl(static_cast<SOCKET>(sd), SIO_KEEPALIVE_VALS,
                       &ka, sizeof(ka), nullptr, 0, &bytesRet, nullptr, nullptr);
        }
    }
#endif
    // 必须收到下位机应用层协议握手应答后才允许进入 Connected，防止 TUN 代理/半开连接误报“已连接”
    beginProtocolHandshake();
}

void TcpCommManager::onSocketDisconnected()
{
    if (sender() != m_socket.data()) return;

    m_rxTimer.stop();
    if (m_state == Connected && m_socket && m_socket->bytesAvailable() > 0) {
        const qint64 avail = m_socket->bytesAvailable();
        if (m_rxLen + avail > m_rxBuffer.size())
            m_rxBuffer.resize(m_rxLen + int(avail));
        const qint64 got = m_socket->read(m_rxBuffer.data() + m_rxLen, avail);
        if (got > 0) m_rxLen += int(got);
        processRxBuffer();
    }

    destroySocket();

    if (m_autoReconnect && !m_targetAddr.isNull()) {
        setState(Reconnecting);
        if (!m_reconnectTimer->isActive()) {
            m_reconnectTimer->start(m_reconnectIntervalMs);
        }
    } else {
        setState(Disconnected);
    }
}

void TcpCommManager::onSocketError(QAbstractSocket::SocketError socketError)
{
    if (sender() != m_socket.data() || m_state == Disconnected) return;

    const QString errStr = m_socket ? m_socket->errorString() : QStringLiteral("Socket 错误");
    if (m_state == Connecting || m_state == Reconnecting) {
        handleLinkFailure(errStr, /*quiet=*/(m_state == Reconnecting));
        return;
    }

    if (m_state == Connected) {
        if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState ||
            socketError != QAbstractSocket::SocketTimeoutError) {
            qWarning().noquote() << QStringLiteral("[NET] socket error while connected (%1): %2")
                                        .arg(int(socketError)).arg(errStr);
            handleLinkFailure(QStringLiteral("设备连接异常：%1").arg(errStr));
        }
    }
}

void TcpCommManager::onReconnectTimer()
{
    tryReconnect();
}

void TcpCommManager::onConnectTimeout()
{
    if (m_state != Connecting && m_state != Reconnecting) return;

    const QString msg = m_handshakePending
        ? QStringLiteral("设备协议握手超时（未收到下位机应答）")
        : QStringLiteral("连接设备超时");
    qWarning().noquote() << QStringLiteral("[NET] %1 (%2:%3)")
                                .arg(msg, m_targetAddr.toString()).arg(m_targetPort);
    handleLinkFailure(msg, /*quiet=*/(m_state == Reconnecting));
}

void TcpCommManager::onHeartbeatTimer()
{
    if (m_state != Connected) {
        m_heartbeatTimer.stop();
        return;
    }
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState) {
        handleLinkFailure(QStringLiteral("设备连接已失效，正在重新连接"));
        return;
    }
    if (m_lastRxClock.isValid() && m_lastRxClock.elapsed() < qMax(500, m_heartbeatIntervalMs - 500)) {
        return;
    }
    if (hasPendingCmd(CMD_KEEPALIVE)) {
        return;
    }
    sendRequest(CMD_KEEPALIVE, nullptr, 0, qMin(2000, m_handshakeTimeoutMs));
}

// ============================================================================
// 帧构建 / 发送
// ============================================================================
QByteArray TcpCommManager::buildFrame(uint8_t cmd, const void *payload, uint16_t payloadLen)
{
    uint16_t totalLen = FRAME_HEADER_LEN + payloadLen;
    if (totalLen > FRAME_MAX_LEN) return QByteArray();
    QByteArray frame(totalLen, Qt::Uninitialized);
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    hdr->sof = FRAME_SOF;
    hdr->cmd = cmd;
    hdr->len = qToLittleEndian(totalLen);
    hdr->seq = qToLittleEndian(nextSeq());
    if (payload && payloadLen > 0) {
        std::memcpy(frame.data() + FRAME_HEADER_LEN, payload, payloadLen);
    }
    return frame;
}

bool TcpCommManager::sendFrame(const QByteArray &frame)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState ||
        frame.size() < static_cast<int>(FRAME_HEADER_LEN) || frame.size() > static_cast<int>(FRAME_MAX_LEN)) {
        if (frame.size() >= static_cast<int>(FRAME_HEADER_LEN)) {
            frame_header_t hdr;
            std::memcpy(&hdr, frame.constData(), sizeof(hdr));
            const uint16_t seq = qFromLittleEndian(hdr.seq);
            dequeueCmd(seq);
            if (m_state == Connected) {
                const quint64 epoch = m_rxEpoch;
                QTimer::singleShot(0, this, [this, seq, epoch]() {
                    if (m_rxEpoch == epoch && m_state == Connected) {
                        emit commandFailed(seq, -1);
                        handleLinkFailure(QStringLiteral("TCP 连接已失效，正在重新连接"));
                    }
                });
            }
        }
        return false;
    }
    frame_header_t hdr;
    std::memcpy(&hdr, frame.constData(), sizeof(hdr));
    const uint16_t frameLen = qFromLittleEndian(hdr.len);
    const uint16_t seq = qFromLittleEndian(hdr.seq);
    if (hdr.sof != FRAME_SOF || frameLen != frame.size()) {
        dequeueCmd(seq);
        emit errorOccurred(QStringLiteral("Not Send Frame，SOF or len is failed"));
        return false;
    }
    const qint64 written = m_socket->write(frame);
    if (written != frame.size()) {
        dequeueCmd(seq);
        const QString err = m_socket->errorString();
        if (m_state == Connected) {
            const quint64 epoch = m_rxEpoch;
            QTimer::singleShot(0, this, [this, seq, epoch, err]() {
                if (m_rxEpoch == epoch && m_state == Connected) {
                    emit commandFailed(seq, -1);
                    handleLinkFailure(QStringLiteral("TCP 发送失败：%1，正在重新连接").arg(err));
                }
            });
        } else {
            emit errorOccurred(QStringLiteral("TCP write failed：%1").arg(err));
        }
        return false;
    }
    enqueueCmd(hdr.cmd, seq);
    qInfo().noquote() << QStringLiteral("[TX] TCP cmd=0x%1 seq=%2 bytes=%3")
                         .arg(hdr.cmd, 2, 16, QLatin1Char('0')).arg(seq).arg(frame.size());
    return true;
}

// ============================================================================
// 命令发送接口
// ============================================================================
void TcpCommManager::sendQueryIp()
{
    QByteArray frame = buildFrame(CMD_QUERY_IP, nullptr, 0);
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    enqueueCmd(CMD_QUERY_IP, qFromLittleEndian(hdr->seq));
    sendFrame(frame);
}

void TcpCommManager::sendQueryDeviceInfo()
{
    QByteArray frame = buildFrame(CMD_QUERY_DEVICE_INFO, nullptr, 0);
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    enqueueCmd(CMD_QUERY_DEVICE_INFO, qFromLittleEndian(hdr->seq));
    sendFrame(frame);
}

qint64 TcpCommManager::currentUtcEpochNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

uint16_t TcpCommManager::sendSyncTime(const time_sync_req_t &request)
{
    return sendRequest(CMD_SYNC_TIME, &request, sizeof(request));
}

uint16_t TcpCommManager::sendQueryTimeStatus()
{
    return sendRequest(CMD_QUERY_TIME_STATUS);
}

void TcpCommManager::sendQueryTriggerOptions()
{
    sendRequest(CMD_QUERY_TRIGGER_OPTIONS);
}

uint16_t TcpCommManager::sendQueryBoardCaps()
{
    return sendRequest(CMD_QUERY_BOARD_CAPS);
}

uint16_t TcpCommManager::sendSelectBoard(uint16_t boardId)
{
    select_board_req_t req{};
    req.board_id = qToLittleEndian<quint16>(boardId);
    return sendRequest(CMD_SELECT_BOARD, &req, sizeof(req), 5000);
}

uint16_t TcpCommManager::sendSaveDefaultCfg()
{
    return sendRequest(CMD_SAVE_DEFAULT_CFG, nullptr, 0, 5000);
}

uint16_t TcpCommManager::sendQueryActiveCfg()
{
    return sendRequest(CMD_QUERY_ACTIVE_CFG, nullptr, 0, 2000);
}

uint16_t TcpCommManager::sendQueryHostTelemetry()
{
    return sendRequest(CMD_QUERY_HOST_TELEMETRY, nullptr, 0, 2000);
}

uint16_t TcpCommManager::sendHostControl(uint8_t action)
{
    host_control_req_t req{};
    req.magic = qToLittleEndian<quint32>(FRAME_HOST_CONTROL_MAGIC);
    req.action = action;
    req.flags = 0;
    req.reserved = 0;
    const uint16_t seq = sendRequest(CMD_HOST_CONTROL, &req, sizeof(req), 5000);
    m_pendingHostControlSeq = seq;
    m_pendingHostControlAction = action;
    return seq;
}

uint16_t TcpCommManager::sendSetSampleRateHz(uint32_t sampleRateHz)
{
    sample_rate_cfg_t cfg{};
    cfg.sample_rate_hz = qToLittleEndian<quint32>(sampleRateHz);
    return sendRequest(CMD_SET_SAMPLE_RATE_HZ, &cfg, sizeof(cfg));
}

uint16_t TcpCommManager::sendSetChFrontend(const ch_frontend_cfg_t &cfg)
{
    ch_frontend_cfg_t encoded{};
    encoded.ac_mask = qToLittleEndian<quint32>(cfg.ac_mask);
    encoded.gnd_mask = qToLittleEndian<quint32>(cfg.gnd_mask);
    encoded.imp_50ohm_mask = qToLittleEndian<quint32>(cfg.imp_50ohm_mask);
    return sendRequest(CMD_SET_CH_FRONTEND, &encoded, sizeof(encoded));
}

void TcpCommManager::sendSetIp(const ip_config_t &cfg)
{
    QByteArray frame = buildFrame(CMD_SET_IP, &cfg, sizeof(ip_config_t));
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    enqueueCmd(CMD_SET_IP, qFromLittleEndian(hdr->seq));
    sendFrame(frame);
}

uint16_t TcpCommManager::sendRequest(uint8_t cmd, const void *payload, uint16_t len, int timeoutMs)
{
    const QByteArray frame = buildFrame(cmd, payload, len);
    const uint16_t seq = qFromLittleEndian<quint16>(frame.constData() + 4);
    enqueueCmd(cmd, seq, timeoutMs);
    sendFrame(frame);
    return seq;
}

uint16_t TcpCommManager::sendModuleCfg(const module_cfg_t &cfg, bool triggerEvents)
{
    if (!triggerEvents) return sendRequest(CMD_SET_MODULE_CFG, &cfg, sizeof(cfg));
    QByteArray payload(reinterpret_cast<const char *>(&cfg), sizeof(cfg));
    payload.append(char(FRAME_MODULE_TRIGGER_EVENTS));
    return sendRequest(CMD_SET_MODULE_CFG, payload.constData(), uint16_t(payload.size()));
}

uint16_t TcpCommManager::sendStartAcq(bool force)
{
    m_haveExpectedSeq = false;
    m_lostPackets = 0;
    const uint8_t option = FRAME_START_FORCE_CAPTURE;
    if (force) return sendRequest(CMD_START_ACQ, &option, sizeof(option));
    return sendRequest(CMD_START_ACQ);
}

uint16_t TcpCommManager::sendStopAcq()
{
    // SMB 最后一段和结束标记可能需要等待设备写盘。
    return sendRequest(CMD_STOP_ACQ, nullptr, 0, 30000);
}

uint16_t TcpCommManager::sendSetChCfg(const ch_cfg_t &cfg)
{
    return sendRequest(CMD_SET_CH_CFG, &cfg, sizeof(cfg));
}

uint16_t TcpCommManager::sendSetChCoupling(uint32_t acMask)
{
    ch_coupling_cfg_t cfg{};
    cfg.ac_mask = qToLittleEndian<quint32>(acMask);
    return sendRequest(CMD_SET_CH_COUPLING, &cfg, sizeof(cfg));
}

uint16_t TcpCommManager::sendSetTrigExt(const trig_ext_cfg_t &cfg)
{
    trig_ext_cfg_t encoded{};
    encoded.pulse_bot_01us = qToLittleEndian<quint16>(cfg.pulse_bot_01us);
    encoded.pulse_top_01us = qToLittleEndian<quint16>(cfg.pulse_top_01us);
    encoded.holdoff_us = qToLittleEndian<quint32>(cfg.holdoff_us);
    return sendRequest(CMD_SET_TRIG_EXT, &encoded, sizeof(encoded));
}

uint16_t TcpCommManager::sendSetUploadMask(uint32_t chMask)
{
    const quint32 encoded = qToLittleEndian<quint32>(chMask);
    return sendRequest(CMD_SET_UPLOAD_MASK, &encoded, sizeof(encoded));
}

uint16_t TcpCommManager::sendSetSmbPreview(uint32_t previewMask, uint16_t intervalMs, uint16_t maxPoints)
{
    smb_preview_cfg_t cfg{};
    cfg.preview_ch_mask = qToLittleEndian<quint32>(previewMask);
    cfg.interval_ms = qToLittleEndian<quint16>(intervalMs);
    cfg.max_points = qToLittleEndian<quint16>(maxPoints);
    return sendRequest(CMD_SET_SMB_PREVIEW, &cfg, sizeof(cfg));
}

uint16_t TcpCommManager::sendSoftTrigger()
{
    return sendRequest(CMD_SOFT_TRIGGER);
}

uint16_t TcpCommManager::sendForceTrigger(quint32 armId)
{
    const auto request = qToLittleEndian(armId);
    return sendRequest(CMD_FORCE_TRIGGER, &request, sizeof(request));
}

uint16_t TcpCommManager::sendSaveData(const save_cfg_t &cfg)
{
    return sendRequest(CMD_SAVE_DATA, &cfg, sizeof(cfg));
}

uint16_t TcpCommManager::sendDeleteRecord(uint64_t recordId)
{
    const quint64 encoded = qToLittleEndian<quint64>(recordId);
    return sendRequest(CMD_DELETE_DATA, &encoded, sizeof(encoded), 10000);
}

void TcpCommManager::sendQueryStorage()
{
    QByteArray frame = buildFrame(CMD_QUERY_STORAGE, nullptr, 0);
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    enqueueCmd(CMD_QUERY_STORAGE, qFromLittleEndian(hdr->seq));
    sendFrame(frame);
}

void TcpCommManager::sendKeepalive()
{
    QByteArray frame = buildFrame(CMD_KEEPALIVE, nullptr, 0);
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    enqueueCmd(CMD_KEEPALIVE, qFromLittleEndian(hdr->seq));
    sendFrame(frame);
}

void TcpCommManager::sendListRecords(uint64_t afterId, uint16_t maxCnt)
{
    record_list_req_t req;
    req.after_record_id = afterId;
    req.max_count = maxCnt;
    QByteArray frame = buildFrame(CMD_LIST_RECORDS, &req, sizeof(record_list_req_t));
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    enqueueCmd(CMD_LIST_RECORDS, qFromLittleEndian(hdr->seq));
    sendFrame(frame);
}

void TcpCommManager::sendDownloadFile(uint64_t recordId, uint32_t fileId,
                                       uint64_t offset, uint16_t maxBytes)
{
    record_file_read_req_t req;
    req.record_id = recordId;
    req.file_id = fileId;
    req.offset = offset;
    req.max_bytes = maxBytes;
    QByteArray frame = buildFrame(CMD_DOWNLOAD_FILE, &req, sizeof(record_file_read_req_t));
    frame_header_t *hdr = reinterpret_cast<frame_header_t *>(frame.data());
    enqueueCmd(CMD_DOWNLOAD_FILE, qFromLittleEndian(hdr->seq));
    sendFrame(frame);
}

void TcpCommManager::sendTriggerAcq()
{
    emit errorOccurred(QStringLiteral("The current lower-level protocol does not include a command for single-shot data acquisition. Please use CMD_SET_MODULE_CFG to configure fixed-length acquisition, and then trigger it via CMD_SOFT_TRIGGER."));
}

void TcpCommManager::sendCommand(const QByteArray &frame)
{
    if (frame.size() < static_cast<int>(FRAME_HEADER_LEN) || frame.size() > static_cast<int>(FRAME_MAX_LEN))
        return;

    frame_header_t hdr;
    memcpy(&hdr, frame.constData(), sizeof(frame_header_t));
    hdr.len = qFromLittleEndian(hdr.len);
    hdr.seq = qFromLittleEndian(hdr.seq);
    if (hdr.sof != FRAME_SOF || hdr.len != frame.size()) {
        emit errorOccurred(QStringLiteral("Refuse to send invalid protocol frames len=%1 actual=%2").arg(hdr.len).arg(frame.size()));
        return;
    }

    enqueueCmd(hdr.cmd, hdr.seq);
    sendFrame(frame);
}

// ============================================================================
// 接收处理（单端口，所有帧走同一缓冲区）
// ============================================================================
void TcpCommManager::onSocketReadyRead()
{
    if (!m_rxTimer.isActive()) m_rxTimer.start(0);
}

void TcpCommManager::readSocketBatch()
{
    if (!m_socket) return;
    if (m_rxBuffer.size() < kRxBufferCapacity)
        m_rxBuffer.resize(kRxBufferCapacity);
    const int freeSpace = m_rxBuffer.size() - m_rxLen;
    if (freeSpace > 0) {
        const qint64 toRead = qMin<qint64>(freeSpace, kReceiveBatchBytes);
        const qint64 got = m_socket->read(m_rxBuffer.data() + m_rxLen, toRead);
        if (got > 0) m_rxLen += int(got);
    }
    processRxBuffer();
    if (m_socket && m_socket->bytesAvailable() && !m_rxTimer.isActive()) m_rxTimer.start(0);
}

void TcpCommManager::processRxBuffer()
{
    if (m_processingRx) {
        m_rxPending = true;
        return;
    }
    m_processingRx = true;
    struct ReentrancyGuard {
        bool &flag;
        ~ReentrancyGuard() { flag = false; }
    } guard{m_processingRx};

    do {
        m_rxPending = false;
        const quint64 epoch = m_rxEpoch;
        const int bufSize = m_rxLen;
        if (bufSize < static_cast<int>(FRAME_HEADER_LEN)) break;
        const char *baseData = m_rxBuffer.constData();
        int offset = 0;

        bool hasUploadBatch = false;
        uint32_t batchMask = 0;
        uint64_t batchFirstPoint = 0;
        uint64_t batchTotalPoints = 0;
        uint32_t batchPointCount = 0;
        auto flushUploadBatch = [&]() {
            if (!hasUploadBatch) return;
            hasUploadBatch = false;
            const uint32_t mask = batchMask;
            const uint64_t firstPt = batchFirstPoint;
            const uint64_t totalPts = batchTotalPoints;
            const uint16_t cnt = static_cast<uint16_t>(batchPointCount);
            batchPointCount = 0;
            emit uploadArrived(mask, firstPt, totalPts, cnt);
        };

        while (bufSize - offset >= static_cast<int>(FRAME_HEADER_LEN)) {
            if (epoch != m_rxEpoch) return;
            if (static_cast<quint8>(baseData[offset]) != FRAME_SOF) {
                flushUploadBatch();
                if (epoch != m_rxEpoch) return;
                const void *found = std::memchr(baseData + offset + 1, FRAME_SOF,
                                                static_cast<size_t>(bufSize - offset - 1));
                if (!found) {
                    offset = bufSize;
                    break;
                }
                offset = static_cast<int>(static_cast<const char *>(found) - baseData);
                continue;
            }
            const auto *headerBytes = reinterpret_cast<const uchar *>(baseData + offset);
            const uint16_t frameLen = qFromLittleEndian<quint16>(headerBytes + 2);
            if (frameLen < FRAME_HEADER_LEN || frameLen > FRAME_MAX_LEN) {
                flushUploadBatch();
                if (epoch != m_rxEpoch) return;
                emit errorOccurred(QStringLiteral("Received illegal protocol frame length %1. Re-synchronization is in progress.").arg(frameLen));
                ++offset;
                continue;
            }
            if (bufSize - offset < frameLen) break;

            const frame_header_t hdr{headerBytes[0], headerBytes[1], frameLen,
                                     qFromLittleEndian<quint16>(headerBytes + 4)};
            const int payloadLen = frameLen - FRAME_HEADER_LEN;
            const char *payloadBytes = baseData + offset + FRAME_HEADER_LEN;
            offset += frameLen;
            m_keepaliveTimeouts = 0;
            m_consecutiveTimeouts = 0;
            m_lastRxClock.restart();

            if (hdr.cmd == CMD_DATA_UPLOAD) {
                if (m_waveformEnabled) {
                    uint32_t uMask = 0;
                    uint64_t uFirst = 0;
                    uint64_t uTotal = 0;
                    uint16_t uCount = 0;
                    if (handleDataUpload(hdr, payloadBytes, payloadLen,
                                         &uMask, &uFirst, &uTotal, &uCount)) {
                        if (hasUploadBatch &&
                            uMask == batchMask &&
                            uTotal == batchTotalPoints &&
                            uFirst == batchFirstPoint + batchPointCount &&
                            batchPointCount + uCount <= 0xFFFFu) {
                            batchPointCount += uCount;
                        } else if (hasUploadBatch &&
                                   (uMask & batchMask) == 0u &&
                                   uFirst == batchFirstPoint &&
                                   uCount == batchPointCount &&
                                   uTotal == batchTotalPoints) {
                            batchMask |= uMask;
                        } else {
                            flushUploadBatch();
                            if (epoch != m_rxEpoch) return;
                            hasUploadBatch = true;
                            batchMask = uMask;
                            batchFirstPoint = uFirst;
                            batchTotalPoints = uTotal;
                            batchPointCount = uCount;
                        }
                    } else {
                        flushUploadBatch();
                    }
                }
                continue;
            }

            flushUploadBatch();
            if (epoch != m_rxEpoch) return;

            if (hdr.cmd == CMD_PREVIEW_DATA) {
                if (m_previewEnabled) handlePreviewData(hdr, payloadBytes, payloadLen);
                continue;
            }
            if (hdr.cmd == CMD_TRIGGER_ROUND) {
                if (payloadLen == static_cast<int>(sizeof(trigger_round_t)))
                    emit triggerRoundPublished(qFromLittleEndian<quint64>(payloadBytes),
                                               qFromLittleEndian<quint32>(payloadBytes + 8));
                continue;
            }
            if (hdr.cmd == CMD_TRIGGER_EVENT) {
                if (payloadLen == static_cast<int>(sizeof(trigger_event_t))) {
                    const auto event = static_cast<quint8>(payloadBytes[4]);
                    if (event <= FRAME_TRIGGER_EVENT_SOFTWARE)
                        emit triggerEventReceived(qFromLittleEndian<quint32>(payloadBytes), event);
                }
                continue;
            }
            if (hdr.cmd == CMD_RECORD_STATS) {
                if (payloadLen == static_cast<int>(sizeof(record_stats_t))) {
                    record_stats_t st{};
                    std::memcpy(&st, payloadBytes, sizeof(st));
                    st.record_id         = qFromLittleEndian(st.record_id);
                    st.written_points    = qFromLittleEndian(st.written_points);
                    st.written_bytes     = qFromLittleEndian(st.written_bytes);
                    st.write_kbps        = qFromLittleEndian(st.write_kbps);
                    st.elapsed_ms        = qFromLittleEndian(st.elapsed_ms);
                    st.fifo_hwm_permille = qFromLittleEndian(st.fifo_hwm_permille);
                    st.fifo_overflows    = qFromLittleEndian(st.fifo_overflows);
                    st.ring_stalls       = qFromLittleEndian(st.ring_stalls);
                    st.flags             = qFromLittleEndian(st.flags);
                    emit recordStatsReceived(st);
                }
                continue;
            }
            const QByteArray payload(payloadBytes, payloadLen);
            if (hdr.cmd == CMD_ACQ_COMPLETE) {
                if (payload.size() == static_cast<int>(sizeof(record_ref_t))) {
                    emit triggeredAcqCompleted(qFromLittleEndian<quint64>(payload.constData()));
                } else {
                    emit errorOccurred(QStringLiteral("0x20 采集完成通知长度错误"));
                }
            } else if (hdr.cmd == CMD_STATUS_RESP) {
                handleStatusResp(hdr, payload);
            } else {
                handleCommandResponse(hdr, payload);
            }
        }

        flushUploadBatch();
        if (epoch != m_rxEpoch) return;
        const int remaining = m_rxLen - offset;
        if (remaining > 0 && offset > 0) {
            std::memmove(m_rxBuffer.data(), m_rxBuffer.constData() + offset, static_cast<size_t>(remaining));
        }
        m_rxLen = remaining > 0 ? remaining : 0;
    } while (m_rxPending && m_rxLen >= static_cast<int>(FRAME_HEADER_LEN));
}

bool TcpCommManager::handleDataUpload(const frame_header_t &hdr, const char *payload, int length,
                                      uint32_t *outMask, uint64_t *outFirstPoint,
                                      uint64_t *outTotalPoints, uint16_t *outPointCount)
{
    if (length < (int)sizeof(upload_header_t))
        return false;

    upload_header_t uh;
    std::memcpy(&uh, payload, sizeof(upload_header_t));
    uh.ch_mask       = qFromLittleEndian(uh.ch_mask);
    uh.first_point   = qFromLittleEndian(uh.first_point);
    uh.total_points  = qFromLittleEndian(uh.total_points);
    uh.pt_count      = qFromLittleEndian(uh.pt_count);

    const int chCount = static_cast<int>(qPopulationCount(uh.ch_mask));
    if (!chCount || !uh.pt_count || uh.first_point > uh.total_points ||
        uh.pt_count > uh.total_points - uh.first_point) {
        emit errorOccurred(QStringLiteral("Invalid waveform data header mask=0x%1 points=%2 total=%3")
                           .arg(uh.ch_mask, 8, 16, QLatin1Char('0'))
                           .arg(uh.pt_count).arg(uh.total_points));
        return false;
    }
    const qint64 expectedBytes = static_cast<qint64>(chCount) * uh.pt_count * 2;
    if (length != static_cast<int>(sizeof(upload_header_t) + expectedBytes)) {
        emit errorOccurred(QStringLiteral("Waveform load length error expected=%1 actual=%2")
                           .arg(sizeof(upload_header_t) + expectedBytes).arg(length));
        return false;
    }

    const char *rawBytes = payload + sizeof(upload_header_t);
    const size_t chStrideBytes = static_cast<size_t>(uh.pt_count) * sizeof(qint16);

#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
    if (m_model) {
        int chIndex = 0;
        quint32 bits = uh.ch_mask;
        while (bits) {
            const int ch = static_cast<int>(qCountTrailingZeroBits(bits));
            bits &= (bits - 1u);
            if (auto *ring = m_model->ensureChannelRing(ch)) {
                ring->writeAtRawBytes(rawBytes + static_cast<size_t>(chIndex) * chStrideBytes,
                                      uh.pt_count, uh.first_point);
            }
            ++chIndex;
        }
    }
#else
    const int totalSamples = chCount * int(uh.pt_count);
    std::vector<qint16> scratch(static_cast<size_t>(totalSamples));
    qFromLittleEndian<quint16>(rawBytes, totalSamples, scratch.data());
    if (m_model) {
        int chIndex = 0;
        quint32 bits = uh.ch_mask;
        while (bits) {
            const int ch = static_cast<int>(qCountTrailingZeroBits(bits));
            bits &= (bits - 1u);
            if (auto *ring = m_model->ensureChannelRing(ch)) {
                ring->writeAt(scratch.data() + chIndex * uh.pt_count, uh.pt_count, uh.first_point);
            }
            ++chIndex;
        }
    }
#endif

    // 丢帧检测
    if (m_haveExpectedSeq) {
        const uint16_t missing = static_cast<uint16_t>(hdr.seq - m_expectedUploadSeq);
        if (missing < 0x8000u) m_lostPackets += missing;
    }
    m_expectedUploadSeq = static_cast<uint16_t>(hdr.seq + 1);
    m_haveExpectedSeq = true;
    m_totalPackets++;

    if (outMask) *outMask = uh.ch_mask;
    if (outFirstPoint) *outFirstPoint = uh.first_point;
    if (outTotalPoints) *outTotalPoints = uh.total_points;
    if (outPointCount) *outPointCount = uh.pt_count;
    return true;
}

void TcpCommManager::handlePreviewData(const frame_header_t &hdr, const char *payload, int length)
{
    Q_UNUSED(hdr);
    if (length < static_cast<int>(sizeof(preview_header_t)))
        return;

    preview_header_t ph{};
    std::memcpy(&ph, payload, sizeof(preview_header_t));
    ph.ch_mask      = qFromLittleEndian(ph.ch_mask);
    ph.first_point  = qFromLittleEndian(ph.first_point);
    ph.total_points = qFromLittleEndian(ph.total_points);
    ph.decim        = qFromLittleEndian(ph.decim);
    ph.pt_count     = qFromLittleEndian(ph.pt_count);

    const int chCount = static_cast<int>(qPopulationCount(ph.ch_mask));
    if (!chCount || !ph.pt_count || !ph.decim)
        return;
    const qint64 expectedBytes = static_cast<qint64>(chCount) * ph.pt_count * 2;
    if (length != static_cast<int>(sizeof(preview_header_t) + expectedBytes))
        return;

    const char *rawBytes = payload + sizeof(preview_header_t);
    const size_t chStrideBytes = static_cast<size_t>(ph.pt_count) * sizeof(qint16);
    const bool resetRound = (ph.flags & FRAME_PREVIEW_FLAG_ROUND_START) != 0;

#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
    if (m_model) {
        int chIndex = 0;
        quint32 bits = ph.ch_mask;
        while (bits) {
            const int ch = static_cast<int>(qCountTrailingZeroBits(bits));
            bits &= (bits - 1u);
            if (auto *ring = m_model->ensureChannelRing(ch)) {
                if (resetRound) ring->clear();
                ring->writeAtRawBytes(rawBytes + static_cast<size_t>(chIndex) * chStrideBytes,
                                      ph.pt_count, ph.first_point);
            }
            ++chIndex;
        }
    }
#else
    const int totalSamples = chCount * int(ph.pt_count);
    std::vector<qint16> scratch(static_cast<size_t>(totalSamples));
    qFromLittleEndian<quint16>(rawBytes, totalSamples, scratch.data());
    if (m_model) {
        int chIndex = 0;
        quint32 bits = ph.ch_mask;
        while (bits) {
            const int ch = static_cast<int>(qCountTrailingZeroBits(bits));
            bits &= (bits - 1u);
            if (auto *ring = m_model->ensureChannelRing(ch)) {
                if (resetRound) ring->clear();
                ring->writeAt(scratch.data() + chIndex * ph.pt_count, ph.pt_count, ph.first_point);
            }
            ++chIndex;
        }
    }
#endif

    m_totalPackets++;
    emit previewDataArrived(ph.ch_mask, ph.first_point, ph.total_points,
                            ph.decim, ph.pt_count, ph.flags, ph.trigger_event);
}

void TcpCommManager::handleStatusResp(const frame_header_t &hdr, const QByteArray &payload)
{
    if (payload.size() != static_cast<int>(sizeof(status_resp_t)))
        return;
    status_resp_t resp;
    memcpy(&resp, payload.constData(), sizeof(status_resp_t));
    resp.status = qFromLittleEndian(resp.status);
    if (m_handshakePending && resp.request_cmd == CMD_KEEPALIVE && hdr.seq == m_handshakeSeq) {
        dequeueCmd(hdr.seq);
        m_handshakePending = false;
        m_handshakeSeq = 0;
        m_connectTimer.stop();
        m_keepaliveTimeouts = 0;
        m_consecutiveTimeouts = 0;
        m_lastRxClock.restart();
        if (resp.status == FRAME_STATUS_OK || resp.status == FRAME_STATUS_UNSUPPORTED) {
            setState(Connected);
            m_heartbeatTimer.start();
            qInfo().noquote() << QStringLiteral("[NET] TCP connected & verified with %1:%2 (local %3)")
                                 .arg(m_targetAddr.toString()).arg(m_targetPort)
                                 .arg(m_socket ? m_socket->localAddress().toString() : QStringLiteral("?"));
        } else {
            handleLinkFailure(QStringLiteral("设备协议握手失败（状态 %1）").arg(resp.status),
                              m_state == Reconnecting);
        }
        return;
    }
    const auto pending = std::find_if(m_pendingCmds.begin(), m_pendingCmds.end(),
        [&hdr, &resp](const PendingCmd &command) {
            return command.seq == hdr.seq && command.cmd == resp.request_cmd;
        });
    if (pending == m_pendingCmds.end()) {
        emit errorOccurred(QStringLiteral("Received status response for unmatched request cmd=0x%1 seq=%2")
                           .arg(resp.request_cmd, 2, 16, QLatin1Char('0')).arg(hdr.seq));
        return;
    }
    if (resp.status != 0) {
        qWarning().noquote() << QStringLiteral("[RX] status for cmd=0x%1 seq=%2 result=%3")
                                    .arg(resp.request_cmd, 2, 16, QLatin1Char('0')).arg(hdr.seq).arg(resp.status);
        emit commandFailed(hdr.seq, resp.status);
    }
    const bool isHostControl = (resp.request_cmd == CMD_HOST_CONTROL);
    uint8_t hostCtrlAction = 0;
    if (isHostControl && hdr.seq == m_pendingHostControlSeq) {
        hostCtrlAction = m_pendingHostControlAction;
        m_pendingHostControlSeq = 0;
        m_pendingHostControlAction = 0;
    }
    emit commandResponse(resp.request_cmd, hdr.seq, payload);
    dequeueCmd(hdr.seq);
    if (isHostControl) {
        emit hostControlResponded(hostCtrlAction, resp.status);
    }
}

void TcpCommManager::handleCommandResponse(const frame_header_t &hdr, const QByteArray &payload)
{
    const auto pending = std::find_if(m_pendingCmds.begin(), m_pendingCmds.end(),
        [&hdr](const PendingCmd &command) { return command.seq == hdr.seq && command.cmd == hdr.cmd; });
    if (pending == m_pendingCmds.end()) {
        if (hdr.cmd == CMD_SYNC_TIME || hdr.cmd == CMD_QUERY_TIME_STATUS ||
            hdr.cmd == CMD_QUERY_ACTIVE_CFG || hdr.cmd == CMD_QUERY_HOST_TELEMETRY) {
            qWarning().noquote() << QStringLiteral("[RX] ignoring late background poll response cmd=0x%1 seq=%2")
                                        .arg(hdr.cmd, 2, 16, QLatin1Char('0')).arg(hdr.seq);
            return;
        }
        emit errorOccurred(QStringLiteral("Command response for unmatched request received cmd=0x%1 seq=%2")
                           .arg(hdr.cmd, 2, 16, QLatin1Char('0')).arg(hdr.seq));
        return;
    }
    switch (hdr.cmd) {
    case CMD_SYNC_TIME:
        if (payload.size() == int(sizeof(time_sync_resp_t))) {
            const auto received = currentUtcEpochNs();
            time_sync_resp_t response;
            memcpy(&response, payload.constData(), sizeof(response));
            emit timeSyncResponded(response, received);
        }
        break;
    case CMD_QUERY_TIME_STATUS:
        if (payload.size() == int(sizeof(time_status_t))) {
            time_status_t status;
            memcpy(&status, payload.constData(), sizeof(status));
            emit timeStatusResponded(status);
        }
        break;
    case CMD_QUERY_TRIGGER_OPTIONS:
        if (payload.size() == 1) {
            const quint8 opts = quint8(payload.at(0));
            m_supportsTimeSync = opts & FRAME_TRIGGER_OPTION_TIME_SYNC;
            m_supportsAutoForce = (opts & FRAME_TRIGGER_OPTION_AUTO_FORCE) != 0;
            m_supportsForceCapture = (opts & FRAME_TRIGGER_OPTION_FORCE_CAPTURE) != 0;
            m_supportsLongCapture = (opts & FRAME_TRIGGER_OPTION_LONG_CAPTURE) != 0;
            m_supportsHardwareCoupling = (opts & FRAME_TRIGGER_OPTION_ACDC_COUPLING) != 0;
            m_supportsExtTrigger = (opts & FRAME_TRIGGER_OPTION_EXT_TRIGGER) != 0;
            m_supportsSmbPreview = (opts & FRAME_TRIGGER_OPTION_SMB_PREVIEW) != 0;
            m_supportsBoardCaps = (opts & FRAME_TRIGGER_OPTION_BOARD_CAPS) != 0;
            emit triggerOptionsChanged();
        }
        break;
    case CMD_QUERY_BOARD_CAPS:
    case CMD_SELECT_BOARD:
        if (payload.size() == static_cast<int>(sizeof(board_caps_t))) {
            board_caps_t caps{};
            std::memcpy(&caps, payload.constData(), sizeof(caps));
            caps.board_id = qFromLittleEndian(caps.board_id);
            caps.cap_flags = qFromLittleEndian(caps.cap_flags);
            caps.max_sample_len_k = qFromLittleEndian(caps.max_sample_len_k);
            caps.max_direct_rate_bps = qFromLittleEndian(caps.max_direct_rate_bps);
            caps.available_boards_mask = qFromLittleEndian(caps.available_boards_mask);
            for (uint32_t i = 0; i < FRAME_MAX_BOARD_RATES; ++i)
                caps.rates_hz[i] = qFromLittleEndian(caps.rates_hz[i]);
            for (uint32_t i = 0; i < FRAME_MAX_BOARD_RANGES; ++i) {
                caps.ranges[i].reserved = qFromLittleEndian(caps.ranges[i].reserved);
                caps.ranges[i].nominal_uv = qFromLittleEndian(caps.ranges[i].nominal_uv);
                caps.ranges[i].full_scale_uv = qFromLittleEndian(caps.ranges[i].full_scale_uv);
            }
            if (caps.rate_count <= FRAME_MAX_BOARD_RATES &&
                caps.range_count <= FRAME_MAX_BOARD_RANGES) {
                m_supportsHardwareCoupling = (caps.cap_flags & FRAME_BOARD_CAP_ACDC_COUPLING) != 0;
                emit boardCapsResponded(caps);
            } else {
                emit errorOccurred(QStringLiteral("板卡能力表条目数超限 (rates=%1 ranges=%2)")
                                   .arg(caps.rate_count).arg(caps.range_count));
            }
        }
        break;
    case CMD_QUERY_ACTIVE_CFG:
        if (payload.size() == static_cast<int>(sizeof(active_cfg_resp_t))) {
            active_cfg_resp_t cfg{};
            std::memcpy(&cfg, payload.constData(), sizeof(cfg));
            cfg.board_id = qFromLittleEndian(cfg.board_id);
            cfg.default_board_id = qFromLittleEndian(cfg.default_board_id);
            cfg.clk_mask = qFromLittleEndian(cfg.clk_mask);
            cfg.sample_rate_hz = qFromLittleEndian(cfg.sample_rate_hz);
            cfg.channel_mask = qFromLittleEndian(cfg.channel_mask);
            cfg.ac_mask = qFromLittleEndian(cfg.ac_mask);
            cfg.gnd_mask = qFromLittleEndian(cfg.gnd_mask);
            cfg.imp_50ohm_mask = qFromLittleEndian(cfg.imp_50ohm_mask);
            cfg.sample_len_k = qFromLittleEndian(cfg.sample_len_k);
            cfg.post_trg_k = qFromLittleEndian(cfg.post_trg_k);
            cfg.trg_level_uv = qFromLittleEndian(cfg.trg_level_uv);
            cfg.pulse_bot_01us = qFromLittleEndian(cfg.pulse_bot_01us);
            cfg.pulse_top_01us = qFromLittleEndian(cfg.pulse_top_01us);
            cfg.holdoff_us = qFromLittleEndian(cfg.holdoff_us);
            cfg.reserved = qFromLittleEndian(cfg.reserved);
            cfg.active_record_id = qFromLittleEndian(cfg.active_record_id);
            emit activeCfgResponded(cfg);
        }
        break;
    case CMD_QUERY_HOST_TELEMETRY:
        if (payload.size() == static_cast<int>(sizeof(host_telemetry_t))) {
            host_telemetry_t t{};
            std::memcpy(&t, payload.constData(), sizeof(t));
            t.flags            = qFromLittleEndian(t.flags);
            t.soc_temp_01c     = qFromLittleEndian(t.soc_temp_01c);
            t.max_temp_01c     = qFromLittleEndian(t.max_temp_01c);
            t.nvme_temp_01c    = qFromLittleEndian(t.nvme_temp_01c);
            t.cpu_usage_01pct  = qFromLittleEndian(t.cpu_usage_01pct);
            t.load_1m_x100     = qFromLittleEndian(t.load_1m_x100);
            t.load_5m_x100     = qFromLittleEndian(t.load_5m_x100);
            t.load_15m_x100    = qFromLittleEndian(t.load_15m_x100);
            t.cpu_cores        = qFromLittleEndian(t.cpu_cores);
            t.mem_total_mib    = qFromLittleEndian(t.mem_total_mib);
            t.mem_used_mib     = qFromLittleEndian(t.mem_used_mib);
            t.reserved0        = qFromLittleEndian(t.reserved0);
            t.boot_uptime_s    = qFromLittleEndian(t.boot_uptime_s);
            t.service_uptime_s = qFromLittleEndian(t.service_uptime_s);
            t.total_usage_s    = qFromLittleEndian(t.total_usage_s);
            t.boot_count       = qFromLittleEndian(t.boot_count);
            emit hostTelemetryResponded(t);
        }
        break;
    case CMD_QUERY_IP:
        if (payload.size() == static_cast<int>(sizeof(ip_config_t))) {
            ip_config_t cfg;
            memcpy(&cfg, payload.constData(), sizeof(ip_config_t));
            emit queryIpResponded(cfg);
        }
        break;
    case CMD_QUERY_DEVICE_INFO:
        if (payload.size() == static_cast<int>(sizeof(device_info_t))) {
            device_info_t info{};
            memcpy(&info, payload.constData(), sizeof(info));
            info.range_mask = qFromLittleEndian(info.range_mask);
            info.clock_mask = qFromLittleEndian(info.clock_mask);
            emit deviceInfoResponded(info);
        }
        break;
    case CMD_START_ACQ:
        if (payload.size() == static_cast<int>(sizeof(record_ref_t))) {
            record_ref_t ref;
            memcpy(&ref, payload.constData(), sizeof(record_ref_t));
            ref.record_id = qFromLittleEndian(ref.record_id);
            emit startAcqResponded(ref.record_id);
        }
        break;
    case CMD_QUERY_STORAGE:
        if (payload.size() == static_cast<int>(sizeof(storage_info_t))) {
            storage_info_t info;
            memcpy(&info, payload.constData(), sizeof(storage_info_t));
            info.total_bytes    = qFromLittleEndian(info.total_bytes);
            info.free_bytes     = qFromLittleEndian(info.free_bytes);
            info.remain_seconds = qFromLittleEndian(info.remain_seconds);
            emit storageInfoResponded(info);
        }
        break;
    case CMD_LIST_RECORDS: {
        if (payload.size() % static_cast<int>(sizeof(record_ref_t)) != 0) {
            emit errorOccurred(QStringLiteral("The length of the record list response is invalid."));
            break;
        }
        int count = payload.size() / sizeof(record_ref_t);
        QVector<record_ref_t> records(count);
        if (count > 0) {
            memcpy(records.data(), payload.constData(), payload.size());
            for (auto &r : records)
                r.record_id = qFromLittleEndian(r.record_id);
        }
        emit recordsListResponded(records);
        break;
    }
    default:
        break;
    }
    emit commandResponse(hdr.cmd, hdr.seq, payload);
    dequeueCmd(hdr.seq);
}

// ============================================================================
// 命令队列管理
// ============================================================================
uint16_t TcpCommManager::nextSeq()
{
    return m_seqCounter++;
}

void TcpCommManager::enqueueCmd(uint8_t cmd, uint16_t seq, int timeoutMs)
{
    for (const PendingCmd &pending : m_pendingCmds) {
        if (pending.seq == seq) return;
    }
    PendingCmd pc;
    pc.cmd = cmd;
    pc.seq = seq;
    pc.deadlineMs = m_cmdClock.elapsed() + qMax(100, timeoutMs);
    m_pendingCmds.push_back(pc);
    if (!m_cmdTimeoutTimer.isActive())
        m_cmdTimeoutTimer.start();
}

void TcpCommManager::dequeueCmd(uint16_t seq)
{
    for (auto it = m_pendingCmds.begin(); it != m_pendingCmds.end(); ++it) {
        if (it->seq == seq) {
            m_pendingCmds.erase(it);
            if (m_pendingCmds.empty())
                m_cmdTimeoutTimer.stop();
            return;
        }
    }
}

void TcpCommManager::clearPendingCmds()
{
    m_pendingCmds.clear();
    m_cmdTimeoutTimer.stop();
    m_pendingHostControlSeq = 0;
    m_pendingHostControlAction = 0;
}

bool TcpCommManager::hasPendingCmd(uint8_t cmd) const
{
    for (const PendingCmd &pending : m_pendingCmds) {
        if (pending.cmd == cmd) return true;
    }
    return false;
}

void TcpCommManager::onCmdTimeout()
{
    if (m_pendingCmds.empty()) {
        m_cmdTimeoutTimer.stop();
        return;
    }
    const qint64 now = m_cmdClock.elapsed();
    std::vector<PendingCmd> expired;
    for (auto it = m_pendingCmds.begin(); it != m_pendingCmds.end(); ) {
        if (now >= it->deadlineMs) {
            expired.push_back(*it);
            it = m_pendingCmds.erase(it);
        } else {
            ++it;
        }
    }
    if (m_pendingCmds.empty())
        m_cmdTimeoutTimer.stop();

    for (const auto &pc : expired) {
        if (m_handshakePending && pc.seq == m_handshakeSeq) {
            qWarning().noquote() << QStringLiteral("[NET] handshake CMD_KEEPALIVE seq=%1 timed out").arg(pc.seq);
            handleLinkFailure(QStringLiteral("设备协议握手超时（未收到下位机应答）"),
                              m_state == Reconnecting);
            return;
        }
        if (m_state != Connected) {
            continue;
        }
        ++m_consecutiveTimeouts;
        if (pc.cmd == CMD_KEEPALIVE) {
            ++m_keepaliveTimeouts;
        }
        emit commandFailed(pc.seq, -1); // 超时
        if (m_state != Connected) {
            return;
        }

        const qint64 silentMs = m_lastRxClock.isValid() ? m_lastRxClock.elapsed() : 1000000LL;
        const bool deadBySilence = (pc.cmd != CMD_KEEPALIVE && silentMs >= 4000);
        if (m_keepaliveTimeouts >= 2 || m_consecutiveTimeouts >= 2 || deadBySilence) {
            qWarning().noquote() << QStringLiteral("[NET] cmd=0x%1 seq=%2 timeout (consecutive=%3 keepalive=%4 silent=%5ms), resetting link")
                                        .arg(pc.cmd, 2, 16, QLatin1Char('0')).arg(pc.seq)
                                        .arg(m_consecutiveTimeouts).arg(m_keepaliveTimeouts).arg(silentMs);
            handleLinkFailure(QStringLiteral("设备通讯无应答，正在重置并重新连接"));
            return;
        }

        // 首次控制命令超时但此前链路有活动：立刻发一帧短超时心跳核实链路是否已断
        if (pc.cmd != CMD_KEEPALIVE && !hasPendingCmd(CMD_KEEPALIVE)) {
            sendRequest(CMD_KEEPALIVE, nullptr, 0, qMin(1500, m_handshakeTimeoutMs));
        }
    }
}
