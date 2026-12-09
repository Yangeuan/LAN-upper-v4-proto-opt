#include "tcp_comm_manager.h"
#include "waveformmodel.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QtEndian>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace {
int g_checks = 0;
#define CHECK(expr) do { \
    ++g_checks; \
    if (!(expr)) { \
        std::fprintf(stderr, "[FAIL] line %d: %s\n", __LINE__, #expr); \
        std::exit(1); \
    } \
} while (false)

bool waitFor(const std::function<bool()> &ready, int timeoutMs = 8000)
{
    QElapsedTimer t;
    t.start();
    while (!ready() && t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    return ready();
}

void spinMs(int ms)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
}

struct MockDeviceServer {
    QTcpServer server;
    bool blackhole = false;        // Accepts TCP SYN, drops all application frames (simulates TUN proxy / hung peer)
    int acceptedCount = 0;
    int keepaliveCount = 0;
    int chCfgCount = 0;
    QList<QPointer<QTcpSocket>> clients;

    MockDeviceServer()
    {
        CHECK(server.listen(QHostAddress::LocalHost, 0));
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this]() {
            while (auto *sock = server.nextPendingConnection()) {
                ++acceptedCount;
                clients.append(sock);
                auto *rx = new QByteArray;
                QObject::connect(sock, &QTcpSocket::disconnected, sock, [sock, rx]() {
                    delete rx;
                    sock->deleteLater();
                });
                QObject::connect(sock, &QTcpSocket::readyRead, sock, [this, sock, rx]() {
                    rx->append(sock->readAll());
                    if (blackhole) {
                        rx->clear();
                        return;
                    }
                    while (rx->size() >= int(FRAME_HEADER_LEN)) {
                        frame_header_t hdr{};
                        std::memcpy(&hdr, rx->constData(), sizeof(hdr));
                        hdr.len = qFromLittleEndian(hdr.len);
                        hdr.seq = qFromLittleEndian(hdr.seq);
                        if (hdr.sof != FRAME_SOF || hdr.len < FRAME_HEADER_LEN || rx->size() < hdr.len)
                            return;
                        rx->remove(0, hdr.len);
                        if (hdr.cmd == CMD_KEEPALIVE) ++keepaliveCount;
                        if (hdr.cmd == CMD_SET_CH_CFG) ++chCfgCount;
                        sendStatusOk(sock, hdr.cmd, hdr.seq);
                    }
                });
            }
        });
    }

    void closeAllClients()
    {
        for (auto &c : clients) {
            if (c) c->close();
        }
        clients.clear();
    }

    static void sendStatusOk(QTcpSocket *sock, uint8_t reqCmd, uint16_t seq)
    {
        status_resp_t st{};
        st.request_cmd = reqCmd;
        st.status = qToLittleEndian<qint32>(FRAME_STATUS_OK);
        frame_header_t hdr{};
        hdr.sof = FRAME_SOF;
        hdr.cmd = CMD_STATUS_RESP;
        hdr.len = qToLittleEndian<quint16>(sizeof(hdr) + sizeof(st));
        hdr.seq = qToLittleEndian<quint16>(seq);
        sock->write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
        sock->write(reinterpret_cast<const char *>(&st), sizeof(st));
        sock->flush();
    }
};

ch_cfg_t makeSampleChCfg()
{
    ch_cfg_t cfg{};
    cfg.enable_mask = qToLittleEndian<quint32>(0x00000001u);
    cfg.range_code[0] = FRAME_RANGE_5V;
    return cfg;
}

void testBlackholeProxyNeverReportsConnected()
{
    std::printf("[T1] Blackhole TCP proxy must never enter Connected...\n");
    MockDeviceServer proxy;
    proxy.blackhole = true;

    WaveformModel model(nullptr, 4, true);
    TcpCommManager comm(&model);
    comm.setConnectTimeout(600);
    comm.setHandshakeTimeout(350);
    comm.setReconnectInterval(250);

    int connectedEvents = 0;
    bool everConnected = false;
    QObject::connect(&comm, &TcpCommManager::connected, [&]() { ++connectedEvents; });
    QObject::connect(&comm, &TcpCommManager::connectionStateChanged, [&](TcpCommManager::ConnState s) {
        if (s == TcpCommManager::Connected) everConnected = true;
    });

    comm.connectToDevice(QHostAddress::LocalHost, proxy.server.serverPort());
    CHECK(waitFor([&]() { return proxy.acceptedCount >= 2; }, 4000));
    spinMs(300);

    CHECK(connectedEvents == 0);
    CHECK(!everConnected);
    CHECK(!comm.isConnected());
    CHECK(comm.connectionState() == TcpCommManager::Reconnecting);

    comm.disconnectFromDevice();
    CHECK(comm.connectionState() == TcpCommManager::Disconnected);
    const int beforeStop = proxy.acceptedCount;
    spinMs(500);
    CHECK(proxy.acceptedCount == beforeStop);
    std::printf("  PASS (accepted=%d blackhole attempts, 0 false Connected)\n", beforeStop);
}

void testSilentFreezeRecoversAndCmd60SucceedsAfterReconnect()
{
    std::printf("[T2] Silent freeze -> 0x60 timeout auto-reset -> reconnect -> 0x60 succeeds...\n");
    MockDeviceServer dev;
    WaveformModel model(nullptr, 4, true);
    TcpCommManager comm(&model);
    comm.setConnectTimeout(800);
    comm.setHandshakeTimeout(400);
    comm.setReconnectInterval(250);
    comm.setHeartbeatInterval(1500);

    int ok60 = 0;
    int failCount = 0;
    int lastFailStatus = 0;
    int discEvents = 0;
    QObject::connect(&comm, &TcpCommManager::commandResponse, [&](uint8_t cmd, uint16_t, const QByteArray &pl) {
        if (cmd == CMD_SET_CH_CFG && pl.size() == int(sizeof(status_resp_t)) &&
            qFromLittleEndian<qint32>(pl.constData() + 1) == FRAME_STATUS_OK) {
            ++ok60;
        }
    });
    QObject::connect(&comm, &TcpCommManager::commandFailed, [&](uint16_t, int32_t st) {
        ++failCount;
        lastFailStatus = st;
    });
    QObject::connect(&comm, &TcpCommManager::disconnected, [&]() { ++discEvents; });

    comm.connectToDevice(QHostAddress::LocalHost, dev.server.serverPort());
    CHECK(waitFor([&]() { return comm.isConnected(); }, 3000));

    // Initial 0x60 succeeds
    comm.sendSetChCfg(makeSampleChCfg());
    CHECK(waitFor([&]() { return ok60 == 1; }, 2000));

    // Freeze server silently (no TCP FIN/RST)
    dev.blackhole = true;
    comm.sendSetChCfg(makeSampleChCfg());

    // First 0x60 times out with -1, triggers fast probe -> auto-disconnects & enters Reconnecting!
    CHECK(waitFor([&]() { return failCount >= 1 && lastFailStatus == -1; }, 4000));
    CHECK(waitFor([&]() { return discEvents >= 1 && !comm.isConnected() &&
                                 comm.connectionState() == TcpCommManager::Reconnecting; }, 4000));

    // Server comes back online
    dev.blackhole = false;
    CHECK(waitFor([&]() { return comm.isConnected(); }, 4000));

    // Sending 0x60 after automatic reconnect MUST succeed immediately without restarting app!
    comm.sendSetChCfg(makeSampleChCfg());
    CHECK(waitFor([&]() { return ok60 == 2; }, 2000));
    comm.disconnectFromDevice();
    std::printf("  PASS (0x60 recovered seamlessly after silent freeze & reconnect)\n");
}

void testIdleSilentPowerOffDetectedByHeartbeat()
{
    std::printf("[T3] Idle silent power-off detected automatically by built-in heartbeat...\n");
    MockDeviceServer dev;
    WaveformModel model(nullptr, 4, true);
    TcpCommManager comm(&model);
    comm.setConnectTimeout(800);
    comm.setHandshakeTimeout(400);
    comm.setReconnectInterval(250);
    comm.setHeartbeatInterval(600);

    int discEvents = 0;
    QObject::connect(&comm, &TcpCommManager::disconnected, [&]() { ++discEvents; });

    comm.connectToDevice(QHostAddress::LocalHost, dev.server.serverPort());
    CHECK(waitFor([&]() { return comm.isConnected(); }, 3000));

    // Power off silently while completely IDLE (no acquisition, no user command)
    dev.blackhole = true;
    CHECK(waitFor([&]() { return discEvents >= 1 && !comm.isConnected() &&
                                 comm.connectionState() == TcpCommManager::Reconnecting; }, 5000));

    // Power back on
    dev.blackhole = false;
    CHECK(waitFor([&]() { return comm.isConnected(); }, 4000));
    comm.disconnectFromDevice();
    std::printf("  PASS (idle silent drop detected & auto-reconnected)\n");
}

void testRepeatedCleanDisconnectReconnectCycles()
{
    std::printf("[T4] Repeated clean disconnect/reconnect cycles (x3) with 0x60...\n");
    MockDeviceServer dev;
    WaveformModel model(nullptr, 4, true);
    TcpCommManager comm(&model);
    comm.setConnectTimeout(800);
    comm.setHandshakeTimeout(400);
    comm.setReconnectInterval(200);

    int ok60 = 0;
    QObject::connect(&comm, &TcpCommManager::commandResponse, [&](uint8_t cmd, uint16_t, const QByteArray &pl) {
        if (cmd == CMD_SET_CH_CFG && pl.size() == int(sizeof(status_resp_t)) &&
            qFromLittleEndian<qint32>(pl.constData() + 1) == FRAME_STATUS_OK) {
            ++ok60;
        }
    });

    comm.connectToDevice(QHostAddress::LocalHost, dev.server.serverPort());
    CHECK(waitFor([&]() { return comm.isConnected(); }, 3000));

    for (int round = 1; round <= 3; ++round) {
        dev.closeAllClients();
        CHECK(waitFor([&]() { return !comm.isConnected(); }, 2000));
        CHECK(waitFor([&]() { return comm.isConnected(); }, 3000));
        comm.sendSetChCfg(makeSampleChCfg());
        CHECK(waitFor([&]() { return ok60 == round; }, 2000));
    }
    comm.disconnectFromDevice();
    std::printf("  PASS (3/3 reconnect cycles + 0x60 OK)\n");
}

void testLiveOfflineLanHostNeverFalseConnected()
{
    std::printf("[T5] Live offline LAN IP 192.168.0.253:9000 (even with TUN active) must not report Connected...\n");
    WaveformModel model(nullptr, 4, true);
    TcpCommManager comm(&model);
    comm.setConnectTimeout(900);
    comm.setHandshakeTimeout(500);
    comm.setReconnectInterval(400);

    bool everConnected = false;
    QObject::connect(&comm, &TcpCommManager::connectionStateChanged, [&](TcpCommManager::ConnState s) {
        if (s == TcpCommManager::Connected) everConnected = true;
    });

    comm.connectToDevice(QHostAddress(QStringLiteral("192.168.0.253")), 9000);
    spinMs(1800);
    CHECK(!everConnected);
    CHECK(!comm.isConnected());
    CHECK(comm.connectionState() == TcpCommManager::Reconnecting ||
          comm.connectionState() == TcpCommManager::Connecting);
    comm.disconnectFromDevice();
    CHECK(comm.connectionState() == TcpCommManager::Disconnected);
    std::printf("  PASS (192.168.0.253 offline -> 0 false Connected)\n");
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testBlackholeProxyNeverReportsConnected();
    testSilentFreezeRecoversAndCmd60SucceedsAfterReconnect();
    testIdleSilentPowerOffDetectedByHeartbeat();
    testRepeatedCleanDisconnectReconnectCycles();
    testLiveOfflineLanHostNeverFalseConnected();
    std::printf("ALL TCP RECONNECT RECOVERY TESTS PASSED (%d checks)\n", g_checks);
    return 0;
}
