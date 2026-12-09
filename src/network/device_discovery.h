#ifndef DEVICE_DISCOVERY_H
#define DEVICE_DISCOVERY_H

#include <QElapsedTimer>
#include <QHostAddress>
#include <QMap>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVector>

class QUdpSocket;

struct DiscoveredDevice {
    QString ip;               // 可用于连接的 IPv4 地址
    QString reportedIp;       // 设备上报的 ip_config_t::ip（可能与 senderIp 一致）
    quint16 port = 9000;
    QString netmask;
    QString gateway;
    QString mac;              // 格式 XX:XX:XX:XX:XX:XX
    QString sourceIface;      // 收到应答的本机网卡描述
    bool hasDeviceInfo = false;
    int analogChannels = 0;
    int cardRange = 0;        // 0=±10V, 1=±40V
    int rttMs = -1;

    QString uniqueKey() const;
    bool isLoopback() const { return ip == QStringLiteral("127.0.0.1"); }
};

class DeviceDiscovery : public QObject
{
    Q_OBJECT
public:
    explicit DeviceDiscovery(QObject *parent = nullptr);
    ~DeviceDiscovery() override;

    bool isDiscovering() const { return m_running; }
    bool isSettingIp() const { return m_setIpRunning; }
    QVector<DiscoveredDevice> devices() const { return m_devices; }

    void startDiscovery(quint16 targetPort = 9000, int timeoutMs = 1200);
    void stopDiscovery();

    void sendRemoteSetIp(const DiscoveredDevice &device,
                         const QString &newIp,
                         const QString &newNetmask,
                         const QString &newGateway,
                         int timeoutMs = 2000);
    void cancelRemoteSetIp();

    static bool parseIpv4(const QString &ipStr, uint8_t out[4]);
    static bool isValidNetmask(const QString &maskStr, uint8_t out[4] = nullptr);
    static bool parseMac(const QString &macStr, uint8_t out[6]);

signals:
    void discoveryStarted(quint16 targetPort, int probedInterfaces);
    void deviceFound(const DiscoveredDevice &device);
    void deviceUpdated(const DiscoveredDevice &device);
    void discoveryFinished(const QVector<DiscoveredDevice> &devices);
    void setIpFinished(bool ok, const QString &newIp, const QString &message);

private:
    struct ProbeSocket {
        QUdpSocket *socket = nullptr;
        QHostAddress localAddr;
        QVector<QHostAddress> targets;
        QString ifaceLabel;
    };

    void sendQueryBurst();
    void handleReadyRead(int probeIndex);
    void handleSetIpReadyRead();
    void finishSetIp(bool ok, const QString &message);
    void sendDeviceInfoProbe(QUdpSocket *sock, const QHostAddress &addr, quint16 port);
    void cleanupSockets();

    static QByteArray buildEmptyFrame(uint8_t cmd, uint16_t seq);
    static QString formatIpv4(const uint8_t bytes[4]);
    static QString formatMac(const uint8_t bytes[6]);
    static bool isZeroBytes(const uint8_t *bytes, int len);

    bool m_running = false;
    quint16 m_targetPort = 9000;
    uint16_t m_queryIpSeq = 0;
    uint16_t m_queryInfoSeq = 0;

    bool m_setIpRunning = false;
    uint16_t m_setIpSeq = 0;
    QString m_pendingNewIp;
    QUdpSocket *m_setIpSocket = nullptr;
    QTimer m_setIpTimer;

    QVector<ProbeSocket> m_probes;
    QVector<DiscoveredDevice> m_devices;
    QMap<QString, int> m_keyToIndex;
    QMap<QString, int> m_addrToIndex; // "senderIp:port" -> index in m_devices

    QTimer m_retryTimer;
    QTimer m_timeoutTimer;
    QElapsedTimer m_elapsed;
};

#endif // DEVICE_DISCOVERY_H
