#include "device_discovery.h"
#include "frame_def.h"

#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QUdpSocket>
#include <QtEndian>
#include <cstring>

QString DiscoveredDevice::uniqueKey() const
{
    if (!mac.isEmpty() && mac != QStringLiteral("00:00:00:00:00:00"))
        return QStringLiteral("%1:%2").arg(mac.toUpper()).arg(port);
    return QStringLiteral("%1:%2").arg(ip).arg(port);
}

DeviceDiscovery::DeviceDiscovery(QObject *parent)
    : QObject(parent)
{
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, [this]() {
        if (m_running) sendQueryBurst();
    });

    m_timeoutTimer.setSingleShot(true);
    connect(&m_timeoutTimer, &QTimer::timeout, this, [this]() {
        if (!m_running) return;
        const QVector<DiscoveredDevice> result = m_devices;
        stopDiscovery();
        emit discoveryFinished(result);
    });

    m_setIpTimer.setSingleShot(true);
    connect(&m_setIpTimer, &QTimer::timeout, this, [this]() {
        if (!m_setIpRunning) return;
        finishSetIp(false, QStringLiteral("等待设备应答超时（若设备已切换至新 IP，请稍候重新搜索确认）"));
    });
}

DeviceDiscovery::~DeviceDiscovery()
{
    stopDiscovery();
    cancelRemoteSetIp();
}

QByteArray DeviceDiscovery::buildEmptyFrame(uint8_t cmd, uint16_t seq)
{
    frame_header_t hdr;
    hdr.sof = FRAME_SOF;
    hdr.cmd = cmd;
    hdr.len = qToLittleEndian<uint16_t>(FRAME_HEADER_LEN);
    hdr.seq = qToLittleEndian<uint16_t>(seq);
    return QByteArray(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
}

QString DeviceDiscovery::formatIpv4(const uint8_t bytes[4])
{
    return QStringLiteral("%1.%2.%3.%4")
        .arg(bytes[0]).arg(bytes[1]).arg(bytes[2]).arg(bytes[3]);
}

QString DeviceDiscovery::formatMac(const uint8_t bytes[6])
{
    return QStringLiteral("%1:%2:%3:%4:%5:%6")
        .arg(bytes[0], 2, 16, QLatin1Char('0'))
        .arg(bytes[1], 2, 16, QLatin1Char('0'))
        .arg(bytes[2], 2, 16, QLatin1Char('0'))
        .arg(bytes[3], 2, 16, QLatin1Char('0'))
        .arg(bytes[4], 2, 16, QLatin1Char('0'))
        .arg(bytes[5], 2, 16, QLatin1Char('0'))
        .toUpper();
}

bool DeviceDiscovery::isZeroBytes(const uint8_t *bytes, int len)
{
    for (int i = 0; i < len; ++i) {
        if (bytes[i] != 0) return false;
    }
    return true;
}

void DeviceDiscovery::cleanupSockets()
{
    for (auto &probe : m_probes) {
        if (probe.socket) {
            probe.socket->disconnect(this);
            probe.socket->close();
            probe.socket->deleteLater();
            probe.socket = nullptr;
        }
    }
    m_probes.clear();
}

void DeviceDiscovery::stopDiscovery()
{
    m_running = false;
    m_retryTimer.stop();
    m_timeoutTimer.stop();
    cleanupSockets();
}

void DeviceDiscovery::startDiscovery(quint16 targetPort, int timeoutMs)
{
    stopDiscovery();

    m_targetPort = (targetPort == 0) ? quint16(FRAME_DEFAULT_PORT) : targetPort;
    m_devices.clear();
    m_keyToIndex.clear();
    m_addrToIndex.clear();

    m_queryIpSeq = static_cast<uint16_t>((m_queryIpSeq + 2u) & 0xFFFFu);
    if (m_queryIpSeq == 0) m_queryIpSeq = 1;
    m_queryInfoSeq = static_cast<uint16_t>((m_queryIpSeq + 1u) & 0xFFFFu);
    if (m_queryInfoSeq == 0) m_queryInfoSeq = 2;

    // 1. 为每块处于活动状态的 IPv4 网卡单独绑定一个临时 UDP 套接字，
    //    避免 Windows 多网卡环境下 0.0.0.0 仅向默认跃点网卡发广播而漏掉直连网口。
    int nicCount = 0;
    const QList<QNetworkInterface> ifaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &iface : ifaces) {
        const auto flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning))
            continue;
        if (flags & QNetworkInterface::IsLoopBack)
            continue;

        const QList<QNetworkAddressEntry> entries = iface.addressEntries();
        for (const QNetworkAddressEntry &entry : entries) {
            const QHostAddress localIp = entry.ip();
            if (localIp.protocol() != QAbstractSocket::IPv4Protocol || localIp.isLoopback())
                continue;

            auto *sock = new QUdpSocket(this);
            if (!sock->bind(localIp, 0, QUdpSocket::ShareAddress)) {
                sock->deleteLater();
                continue;
            }

            ProbeSocket probe;
            probe.socket = sock;
            probe.localAddr = localIp;
            probe.ifaceLabel = iface.humanReadableName().isEmpty()
                ? localIp.toString()
                : QStringLiteral("%1 (%2)").arg(iface.humanReadableName(), localIp.toString());

            const QHostAddress bcast = entry.broadcast();
            if (!bcast.isNull() && bcast.protocol() == QAbstractSocket::IPv4Protocol)
                probe.targets.append(bcast);
            if (!probe.targets.contains(QHostAddress::Broadcast))
                probe.targets.append(QHostAddress::Broadcast);

            const int idx = m_probes.size();
            m_probes.append(probe);
            ++nicCount;
            connect(sock, &QUdpSocket::readyRead, this, [this, idx]() {
                handleReadyRead(idx);
            });
        }
    }

    // 2. 补充本机回环探测，便于直接发现本地运行的模拟下位机 (wd6522_sim_server)
    {
        auto *loSock = new QUdpSocket(this);
        if (loSock->bind(QHostAddress::LocalHost, 0, QUdpSocket::ShareAddress)) {
            ProbeSocket probe;
            probe.socket = loSock;
            probe.localAddr = QHostAddress::LocalHost;
            probe.ifaceLabel = QStringLiteral("本机回环 (127.0.0.1)");
            probe.targets.append(QHostAddress::LocalHost);

            const int idx = m_probes.size();
            m_probes.append(probe);
            connect(loSock, &QUdpSocket::readyRead, this, [this, idx]() {
                handleReadyRead(idx);
            });
        } else {
            loSock->deleteLater();
        }
    }

    // 3. 兜底：若枚举不到任何可用网卡，退回到 AnyIPv4 广播
    if (m_probes.isEmpty()) {
        auto *anySock = new QUdpSocket(this);
        if (anySock->bind(QHostAddress::AnyIPv4, 0, QUdpSocket::ShareAddress)) {
            ProbeSocket probe;
            probe.socket = anySock;
            probe.localAddr = QHostAddress::AnyIPv4;
            probe.ifaceLabel = QStringLiteral("默认网络");
            probe.targets.append(QHostAddress::Broadcast);
            probe.targets.append(QHostAddress::LocalHost);

            const int idx = m_probes.size();
            m_probes.append(probe);
            connect(anySock, &QUdpSocket::readyRead, this, [this, idx]() {
                handleReadyRead(idx);
            });
        } else {
            anySock->deleteLater();
        }
    }

    m_running = true;
    m_elapsed.restart();
    emit discoveryStarted(m_targetPort, nicCount);

    // 立即发第一轮探测，320ms 后按协议要求使用相同 seq 重发一次以抗丢包
    sendQueryBurst();
    const int clampedTimeout = qBound(300, timeoutMs, 5000);
    if (clampedTimeout > 450)
        m_retryTimer.start(320);
    m_timeoutTimer.start(clampedTimeout);
}

void DeviceDiscovery::sendQueryBurst()
{
    const QByteArray frame = buildEmptyFrame(CMD_QUERY_IP, m_queryIpSeq);
    for (const auto &probe : m_probes) {
        if (!probe.socket) continue;
        for (const QHostAddress &target : probe.targets) {
            probe.socket->writeDatagram(frame, target, m_targetPort);
        }
    }
}

void DeviceDiscovery::sendDeviceInfoProbe(QUdpSocket *sock, const QHostAddress &addr, quint16 port)
{
    if (!sock || addr.isNull()) return;
    const QByteArray frame = buildEmptyFrame(CMD_QUERY_DEVICE_INFO, m_queryInfoSeq);
    sock->writeDatagram(frame, addr, port);
}

void DeviceDiscovery::handleReadyRead(int probeIndex)
{
    if (!m_running || probeIndex < 0 || probeIndex >= m_probes.size())
        return;
    QUdpSocket *sock = m_probes[probeIndex].socket;
    if (!sock) return;

    while (sock->hasPendingDatagrams()) {
        QByteArray datagram;
        datagram.resize(static_cast<int>(sock->pendingDatagramSize()));
        QHostAddress sender;
        quint16 senderPort = 0;
        const qint64 n = sock->readDatagram(datagram.data(), datagram.size(), &sender, &senderPort);
        if (n < static_cast<qint64>(FRAME_HEADER_LEN))
            continue;

        // 归一化 IPv4-mapped IPv6 地址（如 ::ffff:192.168.0.81）
        bool okV4 = false;
        const quint32 ipv4Val = sender.toIPv4Address(&okV4);
        const QHostAddress senderV4 = okV4 ? QHostAddress(ipv4Val) : sender;
        const QString senderIpStr = senderV4.toString();

        frame_header_t hdr;
        std::memcpy(&hdr, datagram.constData(), sizeof(hdr));
        if (hdr.sof != FRAME_SOF)
            continue;
        const uint16_t frameLen = qFromLittleEndian(hdr.len);
        const uint16_t seq = qFromLittleEndian(hdr.seq);
        if (frameLen > n || frameLen < FRAME_HEADER_LEN)
            continue;
        const int payloadLen = static_cast<int>(frameLen) - static_cast<int>(FRAME_HEADER_LEN);
        const char *payload = datagram.constData() + FRAME_HEADER_LEN;

        if (hdr.cmd == CMD_QUERY_IP && seq == m_queryIpSeq &&
            payloadLen == static_cast<int>(sizeof(ip_config_t))) {
            ip_config_t cfg;
            std::memcpy(&cfg, payload, sizeof(cfg));

            DiscoveredDevice dev;
            dev.port = (senderPort != 0) ? senderPort : m_targetPort;
            dev.mac = formatMac(cfg.mac);
            dev.reportedIp = isZeroBytes(cfg.ip, 4) ? QString() : formatIpv4(cfg.ip);
            dev.netmask = isZeroBytes(cfg.netmask, 4) ? QString() : formatIpv4(cfg.netmask);
            dev.gateway = isZeroBytes(cfg.gateway, 4) ? QString() : formatIpv4(cfg.gateway);
            dev.sourceIface = m_probes[probeIndex].ifaceLabel;
            dev.rttMs = static_cast<int>(m_elapsed.elapsed());

            // 连接地址优先使用设备上报的有效 IPv4；若命中本机自身网口且设备上报 127.0.0.1 则归并到 127.0.0.1
            bool senderIsLocalHost = senderV4.isLoopback();
            if (!senderIsLocalHost) {
                for (const auto &p : m_probes) {
                    if (p.localAddr == senderV4) {
                        senderIsLocalHost = true;
                        break;
                    }
                }
            }
            if (senderV4.isLoopback() || (senderIsLocalHost && dev.reportedIp == QStringLiteral("127.0.0.1"))) {
                dev.ip = QStringLiteral("127.0.0.1");
            } else if (!dev.reportedIp.isEmpty() && dev.reportedIp != QStringLiteral("127.0.0.1")) {
                dev.ip = dev.reportedIp;
            } else {
                dev.ip = senderIpStr;
            }

            const QString key = dev.uniqueKey();
            const QString addrKey = QStringLiteral("%1:%2").arg(senderIpStr).arg(dev.port);
            auto it = m_keyToIndex.find(key);
            if (it == m_keyToIndex.end()) {
                const int newIdx = m_devices.size();
                m_devices.append(dev);
                m_keyToIndex.insert(key, newIdx);
                m_addrToIndex.insert(addrKey, newIdx);
                emit deviceFound(dev);
                // 立即单播补充查询硬件通道数和量程
                sendDeviceInfoProbe(sock, senderV4, dev.port);
            } else {
                const int existingIdx = it.value();
                m_addrToIndex.insert(addrKey, existingIdx);
                // 同一设备被多网卡探测到时，保留更优的非回环地址和更低延迟
                DiscoveredDevice &cur = m_devices[existingIdx];
                bool changed = false;
                if (cur.isLoopback() && !dev.isLoopback()) {
                    cur.ip = dev.ip;
                    cur.sourceIface = dev.sourceIface;
                    changed = true;
                }
                if (dev.rttMs >= 0 && (cur.rttMs < 0 || dev.rttMs < cur.rttMs)) {
                    cur.rttMs = dev.rttMs;
                    changed = true;
                }
                if (changed) emit deviceUpdated(cur);
            }
        } else if (hdr.cmd == CMD_QUERY_DEVICE_INFO && seq == m_queryInfoSeq &&
                   payloadLen == static_cast<int>(sizeof(device_info_t))) {
            const quint16 devPort = (senderPort != 0) ? senderPort : m_targetPort;
            const QString addrKey = QStringLiteral("%1:%2").arg(senderIpStr).arg(devPort);
            auto it = m_addrToIndex.find(addrKey);
            if (it != m_addrToIndex.end()) {
                device_info_t info;
                std::memcpy(&info, payload, sizeof(info));
                DiscoveredDevice &cur = m_devices[it.value()];
                cur.hasDeviceInfo = true;
                cur.analogChannels = static_cast<int>(info.analog_channels);
                cur.cardRange = static_cast<int>(info.card_range);
                emit deviceUpdated(cur);
            }
        }
    }
}

bool DeviceDiscovery::parseIpv4(const QString &ipStr, uint8_t out[4])
{
    QHostAddress addr;
    if (!addr.setAddress(ipStr.trimmed()) || addr.protocol() != QAbstractSocket::IPv4Protocol)
        return false;
    const quint32 v = addr.toIPv4Address();
    out[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    out[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    out[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    out[3] = static_cast<uint8_t>(v & 0xFFu);
    return true;
}

bool DeviceDiscovery::isValidNetmask(const QString &maskStr, uint8_t out[4])
{
    uint8_t b[4] = {0, 0, 0, 0};
    if (!parseIpv4(maskStr, b)) return false;
    quint32 v = (quint32(b[0]) << 24) | (quint32(b[1]) << 16) | (quint32(b[2]) << 8) | quint32(b[3]);
    int prefix = 0;
    while (v & 0x80000000u) {
        ++prefix;
        v <<= 1;
    }
    if (v != 0 || prefix < 1 || prefix > 30) return false;
    if (out) std::memcpy(out, b, 4);
    return true;
}

bool DeviceDiscovery::parseMac(const QString &macStr, uint8_t out[6])
{
    const QStringList parts = macStr.trimmed().split(QLatin1Char(':'));
    if (parts.size() != 6) return false;
    for (int i = 0; i < 6; ++i) {
        bool ok = false;
        const uint val = parts.at(i).toUInt(&ok, 16);
        if (!ok || val > 0xFFu) return false;
        out[i] = static_cast<uint8_t>(val);
    }
    return true;
}

void DeviceDiscovery::cancelRemoteSetIp()
{
    m_setIpRunning = false;
    m_setIpTimer.stop();
    if (m_setIpSocket) {
        m_setIpSocket->disconnect(this);
        m_setIpSocket->close();
        m_setIpSocket->deleteLater();
        m_setIpSocket = nullptr;
    }
}

void DeviceDiscovery::finishSetIp(bool ok, const QString &message)
{
    const QString targetIp = m_pendingNewIp;
    cancelRemoteSetIp();
    emit setIpFinished(ok, targetIp, message);
}

void DeviceDiscovery::sendRemoteSetIp(const DiscoveredDevice &device,
                                      const QString &newIp,
                                      const QString &newNetmask,
                                      const QString &newGateway,
                                      int timeoutMs)
{
    cancelRemoteSetIp();

    ip_config_t cfg{};
    if (!parseMac(device.mac, cfg.mac)) {
        emit setIpFinished(false, newIp.trimmed(), QStringLiteral("设备 MAC 地址无效，无法下发修改命令"));
        return;
    }
    if (!parseIpv4(newIp, cfg.ip) || cfg.ip[0] == 0 || cfg.ip[0] == 127 || cfg.ip[0] >= 224) {
        emit setIpFinished(false, newIp.trimmed(), QStringLiteral("新 IPv4 地址无效（须为有效单播地址）"));
        return;
    }
    if (!isValidNetmask(newNetmask, cfg.netmask)) {
        emit setIpFinished(false, newIp.trimmed(), QStringLiteral("子网掩码无效（例如 255.255.255.0）"));
        return;
    }
    const QString cleanGw = newGateway.trimmed();
    if (!cleanGw.isEmpty() && cleanGw != QStringLiteral("0.0.0.0")) {
        if (!parseIpv4(cleanGw, cfg.gateway)) {
            emit setIpFinished(false, newIp.trimmed(), QStringLiteral("默认网关 IPv4 地址无效"));
            return;
        }
    }

    QHostAddress peerAddr;
    if (!peerAddr.setAddress(device.ip.trimmed()) || peerAddr.protocol() != QAbstractSocket::IPv4Protocol) {
        emit setIpFinished(false, newIp.trimmed(), QStringLiteral("目标设备当前地址无效"));
        return;
    }

    m_setIpSeq = static_cast<uint16_t>((m_setIpSeq + 1u) & 0xFFFFu);
    if (m_setIpSeq == 0) m_setIpSeq = 1;
    m_pendingNewIp = newIp.trimmed();

    m_setIpSocket = new QUdpSocket(this);
    const QHostAddress bindAddr = peerAddr.isLoopback() ? QHostAddress::LocalHost : QHostAddress::AnyIPv4;
    if (!m_setIpSocket->bind(bindAddr, 0, QUdpSocket::ShareAddress)) {
        finishSetIp(false, QStringLiteral("本地 UDP 套接字绑定失败"));
        return;
    }
    connect(m_setIpSocket, &QUdpSocket::readyRead, this, &DeviceDiscovery::handleSetIpReadyRead);

    QByteArray frame(static_cast<int>(FRAME_HEADER_LEN + sizeof(ip_config_t)), 0);
    frame_header_t hdr;
    hdr.sof = FRAME_SOF;
    hdr.cmd = CMD_SET_IP;
    hdr.len = qToLittleEndian<uint16_t>(static_cast<uint16_t>(frame.size()));
    hdr.seq = qToLittleEndian<uint16_t>(m_setIpSeq);
    std::memcpy(frame.data(), &hdr, sizeof(hdr));
    std::memcpy(frame.data() + FRAME_HEADER_LEN, &cfg, sizeof(cfg));

    m_setIpRunning = true;
    const quint16 port = (device.port != 0) ? device.port : quint16(FRAME_DEFAULT_PORT);
    if (m_setIpSocket->writeDatagram(frame, peerAddr, port) != frame.size()) {
        finishSetIp(false, QStringLiteral("发送修改 IP 指令失败"));
        return;
    }
    m_setIpTimer.start(qBound(500, timeoutMs, 8000));
}

void DeviceDiscovery::handleSetIpReadyRead()
{
    if (!m_setIpRunning || !m_setIpSocket) return;
    while (m_setIpSocket->hasPendingDatagrams()) {
        QByteArray dg;
        dg.resize(static_cast<int>(m_setIpSocket->pendingDatagramSize()));
        const qint64 n = m_setIpSocket->readDatagram(dg.data(), dg.size());
        if (n < static_cast<qint64>(FRAME_HEADER_LEN + sizeof(status_resp_t))) continue;

        frame_header_t hdr;
        std::memcpy(&hdr, dg.constData(), sizeof(hdr));
        if (hdr.sof != FRAME_SOF || hdr.cmd != CMD_STATUS_RESP) continue;
        if (qFromLittleEndian(hdr.seq) != m_setIpSeq) continue;

        status_resp_t resp;
        std::memcpy(&resp, dg.constData() + FRAME_HEADER_LEN, sizeof(resp));
        if (resp.request_cmd != CMD_SET_IP) continue;
        const int32_t st = qFromLittleEndian(resp.status);
        switch (st) {
        case FRAME_STATUS_OK:
            finishSetIp(true, QStringLiteral("设备已受理新 IP (%1)，正在应用并重新搜索确认...").arg(m_pendingNewIp));
            return;
        case FRAME_STATUS_BAD_STATE:
            finishSetIp(false, QStringLiteral("设备当前正在采集中，请先停止采集后再修改 IP"));
            return;
        case FRAME_STATUS_BAD_PARAM:
            finishSetIp(false, QStringLiteral("设备拒绝该网络参数（MAC 不匹配或 IP/掩码不合法）"));
            return;
        case FRAME_STATUS_IO_ERROR:
            finishSetIp(false, QStringLiteral("下位机写入网络配置失败（请检查下位机 root 权限或网口配置）"));
            return;
        default:
            finishSetIp(false, QStringLiteral("修改设备 IP 失败（状态码 %1）").arg(st));
            return;
        }
    }
}
