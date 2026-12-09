#include "MainWindow.h"
#include "channel_inspector.h"
#include "device_storage_controller.h"
#include "measure_panel.h"
#include "parameterpanel.h"
#include "plotarea.h"
#include "record_replay_dialog.h"
#include "scope_dsp.h"
#include "scope_quick_bar.h"
#include "smb_record_reader.h"
#include "tcp_comm_manager.h"
#include "voltageconverter.h"
#include "waveformwidget.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>
#include <QWheelEvent>
#include <QtEndian>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>

namespace {
int g_checks = 0;
#define CHECK(expr) do { \
    ++g_checks; \
    if (!(expr)) { \
        std::fprintf(stderr, "[FAIL] line %d: %s\n", __LINE__, #expr); \
        std::exit(1); \
    } \
} while (false)

bool waitFor(const std::function<bool()> &ready, int timeoutMs = 10000)
{
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    return ready();
}

board_caps_t makeWd7104Caps()
{
    board_caps_t c{};
    c.board_id = FRAME_BOARD_ID_WD7104;
    c.card_range = FRAME_CARD_RANGE_WD7104;
    c.analog_channels = 4;
    c.cap_flags = FRAME_BOARD_CAP_ACDC_COUPLING |
                  FRAME_BOARD_CAP_GND_COUPLING |
                  FRAME_BOARD_CAP_IMP_50OHM |
                  FRAME_BOARD_CAP_RATE_HZ_CMD |
                  FRAME_BOARD_CAP_PREVIEW_ONLY_HIGH_RATE;
    c.max_sample_len_k = 32767;
    c.max_direct_rate_bps = 80u * 1000u * 1000u;
    static const uint32_t kRates[16] = {
        125000000u, 62500000u, 31250000u, 25000000u,
        12500000u, 10000000u, 5000000u, 2500000u,
        1000000u, 500000u, 250000u, 100000u,
        50000u, 25000u, 10000u, 5000u
    };
    c.rate_count = 16;
    for (int i = 0; i < 16; ++i) c.rates_hz[i] = kRates[i];

    struct RangeSpec { uint8_t code; uint8_t flags; uint32_t nomUv; uint32_t fsUv; };
    static const RangeSpec kRanges[9] = {
        {FRAME_RANGE_0_1V, FRAME_RANGE_FLAG_ALLOW_50OHM,   100000u,   174600u},
        {FRAME_RANGE_0_2V, FRAME_RANGE_FLAG_ALLOW_50OHM,   200000u,   348300u},
        {FRAME_RANGE_0_5V, FRAME_RANGE_FLAG_ALLOW_50OHM,   500000u,   619700u},
        {FRAME_RANGE_1V,   FRAME_RANGE_FLAG_ALLOW_50OHM,  1000000u,  1237600u},
        {FRAME_RANGE_2_5V, FRAME_RANGE_FLAG_ALLOW_50OHM,  2500000u,  3105000u},
        {FRAME_RANGE_5V,   0u,                            5000000u,  6578900u},
        {FRAME_RANGE_10V,  0u,                           10000000u, 12393800u},
        {FRAME_RANGE_20V,  0u,                           20000000u, 24752500u},
        {FRAME_RANGE_40V,  0u,                           40000000u, 49295800u}
    };
    c.range_count = 9;
    for (int i = 0; i < 9; ++i) {
        c.ranges[i].range_code = kRanges[i].code;
        c.ranges[i].flags = kRanges[i].flags;
        c.ranges[i].nominal_uv = kRanges[i].nomUv;
        c.ranges[i].full_scale_uv = kRanges[i].fsUv;
    }
    return c;
}

board_caps_t makeWd6522Caps()
{
    board_caps_t c{};
    c.board_id = FRAME_BOARD_ID_WD6522;
    c.card_range = FRAME_CARD_RANGE_6522_40V;
    c.analog_channels = 32;
    c.cap_flags = FRAME_BOARD_CAP_ACDC_COUPLING;
    c.max_sample_len_k = FRAME_CAPTURE_MAX_UNITS;
    c.max_direct_rate_bps = 0;
    static const uint32_t kRates[8] = {
        1000000u, 500000u, 250000u, 100000u, 50000u, 25000u, 10000u, 5000u
    };
    c.rate_count = 8;
    for (int i = 0; i < 8; ++i) c.rates_hz[i] = kRates[i];

    struct RangeSpec { uint8_t code; uint32_t nomUv; uint32_t fsUv; };
    static const RangeSpec kRanges[6] = {
        {FRAME_RANGE_1_25V,  1250000u,  1459000u},
        {FRAME_RANGE_2_5V,   2500000u,  2918000u},
        {FRAME_RANGE_5V,     5000000u,  5835000u},
        {FRAME_RANGE_10V,   10000000u, 11670000u},
        {FRAME_RANGE_20V,   20000000u, 23341000u},
        {FRAME_RANGE_40V,   40000000u, 46683000u}
    };
    c.range_count = 6;
    for (int i = 0; i < 6; ++i) {
        c.ranges[i].range_code = kRanges[i].code;
        c.ranges[i].flags = 0;
        c.ranges[i].nominal_uv = kRanges[i].nomUv;
        c.ranges[i].full_scale_uv = kRanges[i].fsUv;
    }
    return c;
}

struct RecordedCmd {
    uint8_t cmd = 0;
    QByteArray payload;
};

struct MockBoardServer {
    QTcpServer server;
    QString shareRoot;
    bool isWd7104 = true;
    bool wd6522SupportsAcDc = true;
    bool enableDualBoardFeatures = false;
    bool enableHostTelemetry = false;
    bool enableHostControl = false;
    host_telemetry_t mockTelemetry{};
    uint16_t availableBoardsMask = 0;
    active_cfg_resp_t activeCfg6522{};
    active_cfg_resp_t activeCfg7104{};
    uint8_t lastSaveMode = 0;
    bool streamFiniteUpload = false;
    module_cfg_t lastModuleCfg{};
    uint32_t lastUploadMask = 1u;
    quint64 nextRecordId = 100;
    quint64 activeRecordId = 0;
    QVector<RecordedCmd> cmds;

    explicit MockBoardServer(const QString &shareDir) : shareRoot(shareDir)
    {
        QDir().mkpath(shareRoot);
        CHECK(server.listen(QHostAddress::LocalHost, 0));
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this]() {
            while (auto *sock = server.nextPendingConnection()) {
                auto *rxBuf = new QByteArray;
                QObject::connect(sock, &QTcpSocket::disconnected, sock, [sock, rxBuf]() {
                    delete rxBuf;
                    sock->deleteLater();
                });
                QObject::connect(sock, &QTcpSocket::readyRead, sock, [this, sock, rxBuf]() {
                    rxBuf->append(sock->readAll());
                    while (rxBuf->size() >= int(sizeof(frame_header_t))) {
                        frame_header_t hdr{};
                        std::memcpy(&hdr, rxBuf->constData(), sizeof(hdr));
                        hdr.len = qFromLittleEndian(hdr.len);
                        hdr.seq = qFromLittleEndian(hdr.seq);
                        CHECK(hdr.sof == FRAME_SOF && hdr.len >= sizeof(hdr));
                        if (rxBuf->size() < hdr.len) return;
                        const QByteArray body = rxBuf->mid(sizeof(hdr), hdr.len - sizeof(hdr));
                        rxBuf->remove(0, hdr.len);
                        cmds.append({hdr.cmd, body});
                        handleFrame(sock, hdr, body);
                    }
                });
            }
        });
    }

    void clearLog() { cmds.clear(); }

    bool hasCmd(uint8_t cmd) const
    {
        for (const auto &c : cmds) if (c.cmd == cmd) return true;
        return false;
    }

    QByteArray lastPayload(uint8_t cmd) const
    {
        for (int i = cmds.size() - 1; i >= 0; --i)
            if (cmds[i].cmd == cmd) return cmds[i].payload;
        return {};
    }

    void sendFrame(QTcpSocket *sock, uint8_t cmd, uint16_t seq, const void *payload, uint16_t len)
    {
        frame_header_t resp{};
        resp.sof = FRAME_SOF;
        resp.cmd = cmd;
        resp.len = qToLittleEndian<quint16>(sizeof(resp) + len);
        resp.seq = qToLittleEndian<quint16>(seq);
        sock->write(reinterpret_cast<const char *>(&resp), sizeof(resp));
        if (payload && len > 0)
            sock->write(reinterpret_cast<const char *>(payload), len);
        sock->flush();
    }

    void sendStatusOk(QTcpSocket *sock, uint8_t reqCmd, uint16_t seq)
    {
        status_resp_t st{};
        st.request_cmd = reqCmd;
        st.status = qToLittleEndian<qint32>(FRAME_STATUS_OK);
        sendFrame(sock, CMD_STATUS_RESP, seq, &st, sizeof(st));
    }

    void writeMockRecordEnd(quint64 recId)
    {
        if (!recId) return;
        const QString dir = QDir(shareRoot).filePath(QString::number(recId));
        QDir().mkpath(dir);
        QFile f(QDir(dir).filePath(QStringLiteral("record.end")));
        if (f.open(QIODevice::WriteOnly)) {
            smb_record_end_t end{};
            end.record_id = qToLittleEndian<quint64>(recId);
            end.status = qToLittleEndian<qint32>(FRAME_STATUS_OK);
            end.segment_count = 0;
            end.total_points = 0;
            f.write(reinterpret_cast<const char *>(&end), sizeof(end));
        }
    }

    void handleFrame(QTcpSocket *sock, const frame_header_t &hdr, const QByteArray &body)
    {
        switch (hdr.cmd) {
        case CMD_QUERY_IP: {
            ip_config_t ip{};
            ip.ip[0] = 127; ip.ip[3] = 1;
            sendFrame(sock, CMD_QUERY_IP, hdr.seq, &ip, sizeof(ip));
            break;
        }
        case CMD_QUERY_DEVICE_INFO: {
            device_info_t info{};
            if (isWd7104) {
                info.card_range = FRAME_CARD_RANGE_WD7104;
                info.analog_channels = 4;
                info.range_mask = qToLittleEndian<quint16>(0x01FFu);
                info.clock_mask = qToLittleEndian<quint16>(0x00FFu);
            } else {
                info.card_range = FRAME_CARD_RANGE_6522_40V;
                info.analog_channels = 32;
                info.range_mask = qToLittleEndian<quint16>(0x003Fu);
                info.clock_mask = qToLittleEndian<quint16>(0x00FFu);
            }
            sendFrame(sock, CMD_QUERY_DEVICE_INFO, hdr.seq, &info, sizeof(info));
            break;
        }
        case CMD_QUERY_TRIGGER_OPTIONS: {
            const uint8_t opts = 0xFFu;
            sendFrame(sock, CMD_QUERY_TRIGGER_OPTIONS, hdr.seq, &opts, 1);
            break;
        }
        case CMD_QUERY_BOARD_CAPS: {
            board_caps_t caps = isWd7104 ? makeWd7104Caps() : makeWd6522Caps();
            if (!isWd7104 && !wd6522SupportsAcDc)
                caps.cap_flags &= ~FRAME_BOARD_CAP_ACDC_COUPLING;
            if (enableDualBoardFeatures) {
                caps.cap_flags |= FRAME_BOARD_CAP_BOARD_SWITCH |
                                  FRAME_BOARD_CAP_PRESET_PERSIST |
                                  FRAME_BOARD_CAP_STA_COLL;
                caps.available_boards_mask = availableBoardsMask;
            }
            if (enableHostTelemetry) {
                caps.cap_flags |= FRAME_BOARD_CAP_HOST_TELEMETRY;
            }
            if (enableHostControl) {
                caps.cap_flags |= FRAME_BOARD_CAP_HOST_CONTROL;
            }
            sendFrame(sock, CMD_QUERY_BOARD_CAPS, hdr.seq, &caps, sizeof(caps));
            break;
        }
        case CMD_HOST_CONTROL: {
            status_resp_t st{};
            st.request_cmd = hdr.cmd;
            int32_t rc = FRAME_STATUS_BAD_PARAM;
            if (enableHostControl && body.size() == int(sizeof(host_control_req_t))) {
                host_control_req_t req{};
                std::memcpy(&req, body.constData(), sizeof(req));
                const uint32_t magic = qFromLittleEndian(req.magic);
                const uint16_t resv = qFromLittleEndian(req.reserved);
                if (magic == FRAME_HOST_CONTROL_MAGIC && req.flags == 0u && resv == 0u &&
                    (req.action == FRAME_HOST_CONTROL_RESTART_SERVICE ||
                     req.action == FRAME_HOST_CONTROL_FORCE_REBOOT)) {
                    rc = FRAME_STATUS_OK;
                }
            }
            st.status = qToLittleEndian<qint32>(rc);
            sendFrame(sock, CMD_STATUS_RESP, hdr.seq, &st, sizeof(st));
            break;
        }
        case CMD_QUERY_HOST_TELEMETRY: {
            host_telemetry_t wire{};
            wire.flags = qToLittleEndian(mockTelemetry.flags);
            wire.soc_temp_01c = qToLittleEndian(mockTelemetry.soc_temp_01c);
            wire.max_temp_01c = qToLittleEndian(mockTelemetry.max_temp_01c);
            wire.nvme_temp_01c = qToLittleEndian(mockTelemetry.nvme_temp_01c);
            wire.cpu_usage_01pct = qToLittleEndian(mockTelemetry.cpu_usage_01pct);
            wire.load_1m_x100 = qToLittleEndian(mockTelemetry.load_1m_x100);
            wire.load_5m_x100 = qToLittleEndian(mockTelemetry.load_5m_x100);
            wire.load_15m_x100 = qToLittleEndian(mockTelemetry.load_15m_x100);
            wire.cpu_cores = qToLittleEndian(mockTelemetry.cpu_cores);
            wire.mem_total_mib = qToLittleEndian(mockTelemetry.mem_total_mib);
            wire.mem_used_mib = qToLittleEndian(mockTelemetry.mem_used_mib);
            wire.reserved0 = 0;
            wire.boot_uptime_s = qToLittleEndian(mockTelemetry.boot_uptime_s);
            wire.service_uptime_s = qToLittleEndian(mockTelemetry.service_uptime_s);
            wire.total_usage_s = qToLittleEndian(mockTelemetry.total_usage_s);
            wire.boot_count = qToLittleEndian(mockTelemetry.boot_count);
            sendFrame(sock, CMD_QUERY_HOST_TELEMETRY, hdr.seq, &wire, sizeof(wire));
            break;
        }
        case CMD_SELECT_BOARD: {
            if (!enableDualBoardFeatures || body.size() != int(sizeof(select_board_req_t))) {
                sendStatusOk(sock, hdr.cmd, hdr.seq);
                break;
            }
            select_board_req_t req{};
            std::memcpy(&req, body.constData(), sizeof(req));
            const uint16_t target = qFromLittleEndian(req.board_id);
            isWd7104 = (target == FRAME_BOARD_ID_WD7104);
            board_caps_t caps = isWd7104 ? makeWd7104Caps() : makeWd6522Caps();
            if (!isWd7104 && !wd6522SupportsAcDc)
                caps.cap_flags &= ~FRAME_BOARD_CAP_ACDC_COUPLING;
            caps.cap_flags |= FRAME_BOARD_CAP_BOARD_SWITCH |
                              FRAME_BOARD_CAP_PRESET_PERSIST |
                              FRAME_BOARD_CAP_STA_COLL;
            caps.available_boards_mask = availableBoardsMask;
            sendFrame(sock, CMD_SELECT_BOARD, hdr.seq, &caps, sizeof(caps));
            break;
        }
        case CMD_QUERY_ACTIVE_CFG: {
            active_cfg_resp_t cfg = isWd7104 ? activeCfg7104 : activeCfg6522;
            sendFrame(sock, CMD_QUERY_ACTIVE_CFG, hdr.seq, &cfg, sizeof(cfg));
            break;
        }
        case CMD_SAVE_DEFAULT_CFG: {
            if (isWd7104) activeCfg7104.flags |= FRAME_ACTIVE_FLAG_PRESET_SAVED;
            else activeCfg6522.flags |= FRAME_ACTIVE_FLAG_PRESET_SAVED;
            sendStatusOk(sock, hdr.cmd, hdr.seq);
            break;
        }
        case CMD_SYNC_TIME: {
            time_sync_req_t req{};
            if (body.size() == int(sizeof(req)))
                std::memcpy(&req, body.constData(), sizeof(req));
            time_sync_resp_t r{};
            r.client_send_epoch_ns = req.client_send_epoch_ns;
            r.server_recv_epoch_ns = TcpCommManager::currentUtcEpochNs();
            r.server_send_epoch_ns = r.server_recv_epoch_ns;
            r.time_source = FRAME_TIME_SOURCE_PTP_HW;
            r.ptp_locked = 1;
            r.tai_minus_utc_s = 37;
            r.sync_uncertainty_ns = 50000;
            sendFrame(sock, CMD_SYNC_TIME, hdr.seq, &r, sizeof(r));
            break;
        }
        case CMD_QUERY_TIME_STATUS: {
            time_status_t s{};
            s.server_epoch_ns = TcpCommManager::currentUtcEpochNs();
            s.time_source = FRAME_TIME_SOURCE_PTP_HW;
            s.ptp_locked = 1;
            s.tai_minus_utc_s = 37;
            s.sync_uncertainty_ns = 50000;
            sendFrame(sock, CMD_QUERY_TIME_STATUS, hdr.seq, &s, sizeof(s));
            break;
        }
        case CMD_SET_MODULE_CFG: {
            if (body.size() >= int(sizeof(module_cfg_t))) {
                std::memcpy(&lastModuleCfg, body.constData(), sizeof(lastModuleCfg));
                lastModuleCfg.sample_len_k = qFromLittleEndian(lastModuleCfg.sample_len_k);
                lastModuleCfg.post_trg_k = qFromLittleEndian(lastModuleCfg.post_trg_k);
            }
            sendStatusOk(sock, hdr.cmd, hdr.seq);
            break;
        }
        case CMD_SET_UPLOAD_MASK: {
            if (body.size() >= 4)
                lastUploadMask = qFromLittleEndian<quint32>(body.constData());
            sendStatusOk(sock, hdr.cmd, hdr.seq);
            break;
        }
        case CMD_SAVE_DATA: {
            if (body.size() >= 1) lastSaveMode = uint8_t(body.at(0));
            sendStatusOk(sock, hdr.cmd, hdr.seq);
            break;
        }
        case CMD_START_ACQ: {
            record_ref_t ref{};
            activeRecordId = (lastSaveMode != FRAME_SAVE_OFF) ? ++nextRecordId : 0;
            ref.record_id = qToLittleEndian<quint64>(activeRecordId);
            sendFrame(sock, CMD_START_ACQ, hdr.seq, &ref, sizeof(ref));
            if (streamFiniteUpload && lastSaveMode == FRAME_SAVE_OFF &&
                lastModuleCfg.acq_mode == 0 && lastModuleCfg.sample_len_k > 0u) {
                const quint64 totalPts = quint64(lastModuleCfg.sample_len_k) * FRAME_CAPTURE_UNIT_POINTS;
                const qint64 trigIdx = -qint64(lastModuleCfg.post_trg_k) * FRAME_CAPTURE_UNIT_POINTS;
                const uint32_t upMask = lastUploadMask ? lastUploadMask : 1u;
                const int chCount = int(qPopulationCount(upMask));
                const quint32 maxFramePts = quint32((FRAME_MAX_LEN - FRAME_HEADER_LEN - sizeof(upload_header_t)) /
                                                    (size_t(qMax(1, chCount)) * 2u));
                const quint32 chunkPts = qMax<quint32>(1u, maxFramePts);
                auto posPtr = std::make_shared<quint64>(0);
                auto *timer = new QTimer(sock);
                timer->setInterval(1);
                QObject::connect(timer, &QTimer::timeout, sock,
                                 [this, sock, timer, posPtr, totalPts, trigIdx, upMask, chCount, chunkPts]() {
                    if (*posPtr == 0) {
                        trigger_event_t ev{};
                        ev.arm_id = qToLittleEndian<quint32>(1u);
                        ev.event = FRAME_TRIGGER_EVENT_EDGE;
                        sendFrame(sock, CMD_TRIGGER_EVENT, 0, &ev, sizeof(ev));
                    }
                    QByteArray framePayload;
                    for (int batch = 0; batch < 128 && *posPtr < totalPts; ++batch) {
                        const quint64 pos = *posPtr;
                        const quint16 n = quint16(qMin<quint64>(chunkPts, totalPts - pos));
                        framePayload.resize(int(sizeof(upload_header_t)) + chCount * int(n) * 2);
                        upload_header_t uh{};
                        uh.ch_mask = qToLittleEndian(upMask);
                        uh.first_point = qToLittleEndian<quint64>(pos);
                        uh.total_points = qToLittleEndian<quint64>(totalPts);
                        uh.pt_count = qToLittleEndian<quint16>(n);
                        std::memcpy(framePayload.data(), &uh, sizeof(uh));
                        qint16 *dst = reinterpret_cast<qint16 *>(framePayload.data() + sizeof(uh));
                        for (int ci = 0; ci < chCount; ++ci) {
                            qint16 *chDst = dst + ci * int(n);
                            for (quint16 k = 0; k < n; ++k) {
                                const qint64 idx = qint64(pos) + k;
                                const qint16 v = (idx < trigIdx) ? qint16(-10000) : qint16(10000);
                                chDst[k] = qToLittleEndian(v);
                            }
                        }
                        sendFrame(sock, CMD_DATA_UPLOAD, 0, framePayload.constData(), uint16_t(framePayload.size()));
                        *posPtr = pos + n;
                    }
                    if (*posPtr >= totalPts) {
                        record_ref_t doneRef{};
                        doneRef.record_id = 0;
                        sendFrame(sock, CMD_ACQ_COMPLETE, 0, &doneRef, sizeof(doneRef));
                        timer->stop();
                        timer->deleteLater();
                    }
                });
                timer->start();
            }
            break;
        }
        case CMD_STOP_ACQ: {
            if (activeRecordId) {
                writeMockRecordEnd(activeRecordId);
                activeRecordId = 0;
            }
            activeCfg6522.flags &= ~(FRAME_ACTIVE_FLAG_RUNNING | FRAME_ACTIVE_FLAG_STANDALONE);
            activeCfg7104.flags &= ~(FRAME_ACTIVE_FLAG_RUNNING | FRAME_ACTIVE_FLAG_STANDALONE);
            activeCfg6522.active_record_id = 0;
            activeCfg7104.active_record_id = 0;
            sendStatusOk(sock, hdr.cmd, hdr.seq);
            break;
        }
        default:
            sendStatusOk(sock, hdr.cmd, hdr.seq);
            break;
        }
    }
};

void testVoltageConverter()
{
    CHECK(std::fabs(VoltageConverter::nominalRangeForCode(FRAME_RANGE_0_1V) - 0.1) < 1e-9);
    CHECK(std::fabs(VoltageConverter::nominalRangeForCode(FRAME_RANGE_0_2V) - 0.2) < 1e-9);
    CHECK(std::fabs(VoltageConverter::nominalRangeForCode(FRAME_RANGE_0_5V) - 0.5) < 1e-9);
    CHECK(std::fabs(VoltageConverter::nominalRangeForCode(FRAME_RANGE_1V) - 1.0) < 1e-9);
    CHECK(std::fabs(VoltageConverter::effectiveRange(0.1, FRAME_CARD_RANGE_WD7104) - 0.1746) < 1e-9);
    CHECK(std::fabs(VoltageConverter::effectiveRange(1.0, FRAME_CARD_RANGE_WD7104) - 1.2376) < 1e-9);
    CHECK(std::fabs(VoltageConverter::effectiveRange(2.5, FRAME_CARD_RANGE_WD7104) - 3.105) < 1e-9);
    CHECK(std::fabs(VoltageConverter::effectiveRange(40.0, FRAME_CARD_RANGE_WD7104) - 49.2958) < 1e-9);
    // Regression: WD6522 10V / 40V unchanged
    CHECK(std::fabs(VoltageConverter::effectiveRange(10.0, FRAME_CARD_RANGE_6522_10V) - 12.0) < 1e-9);
    CHECK(std::fabs(VoltageConverter::effectiveRange(40.0, FRAME_CARD_RANGE_6522_40V) - 46.683) < 1e-9);
}

void testDualBoardUiAndRouting(const QDir &dataDir, const QDir &outDir)
{
    MockBoardServer mock(outDir.filePath(QStringLiteral("mock_share")));
    QSettings().setValue(QStringLiteral("network/address"), QStringLiteral("127.0.0.1"));
    QSettings().setValue(QStringLiteral("network/port"), mock.server.serverPort());
    QSettings().setValue(QStringLiteral("network/share"), mock.shareRoot);

    MainWindow w;
    w.resize(1500, 960);
    w.show();

    // ---- Test A: Loopback WD7104 identification, dynamic UI & 50Ω safety interlock ----
    CHECK(waitFor([&]() { return w.hasBoardCaps() && w.connectedBoardId() == FRAME_BOARD_ID_WD7104; }));
    auto *sidebar = w.channelSidebar();
    CHECK(sidebar->treeWidget()->topLevelItemCount() == 4);
    auto *allBtn = sidebar->findChild<QPushButton *>(QStringLiteral("filterAllChannels"));
    CHECK(allBtn && allBtn->text() == QStringLiteral("全部 4 路"));
    CHECK(w.sampleRateCombo()->count() == 16);
    CHECK(w.sampleRateCombo()->itemText(0) == QStringLiteral("125 MHz"));
    CHECK(std::fabs(w.sampleRateCombo()->itemData(0, Qt::UserRole).toDouble() - 125000000.0) < 0.5);
    CHECK(sidebar->impedanceRowWidget() && sidebar->impedanceRowWidget()->isVisible());

    // Select CH0, set AC + ±40V, then click 50Ω -> AC disabled, coupling=DC, range <= ±2.5V
    sidebar->setSelectedChannel(0);
    sidebar->couplingButton(1)->click();
    CHECK(w.model()->channel(0).coupling == CouplingMode::AC);
    int idx40 = -1;
    for (int i = 0; i < sidebar->rangeCombo()->count(); ++i) {
        if (std::fabs(sidebar->rangeCombo()->itemData(i).toDouble() - 40.0) < 0.1) {
            idx40 = i;
            break;
        }
    }
    CHECK(idx40 >= 0);
    sidebar->rangeCombo()->setCurrentIndex(idx40);
    CHECK(std::fabs(w.model()->channel(0).configuredRangeV - 40.0) < 0.1);

    sidebar->impedanceButton(1)->click();
    CHECK(w.model()->isChannelImp50Ohm(0));
    CHECK(!sidebar->couplingButton(1)->isEnabled());
    CHECK(w.model()->channel(0).coupling == CouplingMode::DC);
    CHECK(w.model()->channel(0).configuredRangeV <= 2.5 + 1e-6);
    CHECK(sidebar->rangeCombo()->count() == 5);

    // Click 1MΩ -> AC re-enabled, all 9 ranges restored and ±40V selectable
    sidebar->impedanceButton(0)->click();
    CHECK(!w.model()->isChannelImp50Ohm(0));
    CHECK(sidebar->couplingButton(1)->isEnabled());
    CHECK(sidebar->rangeCombo()->count() == 9);
    int idx40Restored = -1;
    for (int i = 0; i < sidebar->rangeCombo()->count(); ++i) {
        if (std::fabs(sidebar->rangeCombo()->itemData(i).toDouble() - 40.0) < 0.1) {
            idx40Restored = i;
            break;
        }
    }
    CHECK(idx40Restored >= 0);
    sidebar->rangeCombo()->setCurrentIndex(idx40Restored);
    CHECK(std::fabs(w.model()->channel(0).configuredRangeV - 40.0) < 0.1);

    // Put CH0 into 50Ω ±1V for the live screenshot & command payload test
    sidebar->impedanceButton(1)->click();
    int idx1V = -1;
    for (int i = 0; i < sidebar->rangeCombo()->count(); ++i) {
        if (std::fabs(sidebar->rangeCombo()->itemData(i).toDouble() - 1.0) < 0.02) {
            idx1V = i;
            break;
        }
    }
    CHECK(idx1V >= 0);
    sidebar->rangeCombo()->setCurrentIndex(idx1V);

    QCoreApplication::processEvents();
    const QPixmap liveShot = w.grab();
    CHECK(!liveShot.isNull() && liveShot.save(outDir.filePath(QStringLiteral("wd7104_live_ui.png"))));

    // ---- Test B: 125 MS/s continuous high-bandwidth auto-routing & finite direct transfer ----
    // Enable CH0..CH3 via tree checkboxes
    for (int ch = 0; ch < 4; ++ch) {
        QTreeWidgetItem *item = sidebar->treeWidget()->topLevelItem(ch);
        CHECK(item != nullptr);
        item->setCheckState(0, Qt::Checked);
    }
    w.sampleRateCombo()->setCurrentIndex(0);
    CHECK(std::fabs(w.selectedSampleRateHz() - 125000000.0) < 0.5);
    if (w.archiveToggleButton()->isChecked()) w.archiveToggleButton()->click();
    CHECK(!w.archiveToggleButton()->isChecked());

    // Enter continuous scope mode: enable autoRoll + timebase >= 100 ms/div
    emit w.liveParamPanel()->autoRollToggled(true);
    w.livePlotArea()->activeWidget()->setTimeScale(200.0);
    QCoreApplication::processEvents();

    mock.clearLog();
    w.quickBar()->runButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_START_ACQ); }));
    CHECK(mock.hasCmd(CMD_SET_CH_FRONTEND));
    {
        const QByteArray fe = mock.lastPayload(CMD_SET_CH_FRONTEND);
        CHECK(fe.size() == int(sizeof(ch_frontend_cfg_t)));
        ch_frontend_cfg_t cfg{};
        std::memcpy(&cfg, fe.constData(), sizeof(cfg));
        CHECK((qFromLittleEndian(cfg.imp_50ohm_mask) & 1u) == 1u);
    }
    CHECK(mock.hasCmd(CMD_SET_SAMPLE_RATE_HZ));
    {
        const QByteArray sr = mock.lastPayload(CMD_SET_SAMPLE_RATE_HZ);
        CHECK(sr.size() == int(sizeof(sample_rate_cfg_t)));
        CHECK(qFromLittleEndian<quint32>(sr.constData()) == 125000000u);
    }
    CHECK(mock.hasCmd(CMD_SET_UPLOAD_MASK));
    {
        const QByteArray um = mock.lastPayload(CMD_SET_UPLOAD_MASK);
        CHECK(um.size() == 4);
        CHECK(qFromLittleEndian<quint32>(um.constData()) == 0u);
    }
    CHECK(mock.hasCmd(CMD_SET_SMB_PREVIEW));
    {
        const QByteArray pv = mock.lastPayload(CMD_SET_SMB_PREVIEW);
        CHECK(pv.size() == int(sizeof(smb_preview_cfg_t)));
        smb_preview_cfg_t cfg{};
        std::memcpy(&cfg, pv.constData(), sizeof(cfg));
        CHECK(qFromLittleEndian(cfg.preview_ch_mask) == 0x0Fu);
    }
    CHECK(mock.hasCmd(CMD_SAVE_DATA));
    {
        const QByteArray sv = mock.lastPayload(CMD_SAVE_DATA);
        CHECK(sv.size() == 1 && uint8_t(sv.at(0)) == FRAME_SAVE_SMB_SEGMENT);
    }

    // Stop continuous capture
    w.quickBar()->runButton()->click();
    CHECK(waitFor([&]() { return !w.isRunning(); }));

    // Switch to finite single-shot at 125 MHz -> direct transfer (FRAME_SAVE_OFF)
    w.livePlotArea()->activeWidget()->setTimeScale(0.001);
    QCoreApplication::processEvents();
    mock.clearLog();
    w.quickBar()->singleButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_START_ACQ); }));
    CHECK(mock.hasCmd(CMD_SET_SAMPLE_RATE_HZ));
    CHECK(qFromLittleEndian<quint32>(mock.lastPayload(CMD_SET_SAMPLE_RATE_HZ).constData()) == 125000000u);
    CHECK(mock.hasCmd(CMD_SET_MODULE_CFG));
    {
        const QByteArray mc = mock.lastPayload(CMD_SET_MODULE_CFG);
        CHECK(mc.size() >= int(sizeof(module_cfg_t)));
        module_cfg_t mcfg{};
        std::memcpy(&mcfg, mc.constData(), sizeof(mcfg));
        CHECK(mcfg.acq_mode == 0);
    }
    CHECK(mock.hasCmd(CMD_SET_UPLOAD_MASK));
    CHECK(qFromLittleEndian<quint32>(mock.lastPayload(CMD_SET_UPLOAD_MASK).constData()) == 0x0Fu);
    CHECK(mock.hasCmd(CMD_SAVE_DATA));
    CHECK(uint8_t(mock.lastPayload(CMD_SAVE_DATA).at(0)) == FRAME_SAVE_OFF);

    w.quickBar()->runButton()->click();
    CHECK(waitFor([&]() { return !w.isRunning(); }));

    // ---- Test C: Disconnect and reconnect to WD6522 -> dynamic recovery ----
    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));
    mock.isWd7104 = false;
    w.commManager()->connectToDevice(QHostAddress::LocalHost, mock.server.serverPort());
    CHECK(waitFor([&]() { return w.hasBoardCaps() && w.connectedBoardId() == FRAME_BOARD_ID_WD6522; }));
    CHECK(sidebar->treeWidget()->topLevelItemCount() == 32);
    CHECK(allBtn->text() == QStringLiteral("全部 32 路"));
    CHECK(w.sampleRateCombo()->count() == 8);
    CHECK(w.sampleRateCombo()->itemText(0) == QStringLiteral("1 MHz"));
    CHECK(w.sampleRateCombo()->itemText(7) == QStringLiteral("5 kHz"));
    CHECK(!sidebar->impedanceRowWidget()->isVisible());

    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));

    // ---- Test D: Real simulated WD7104 v2 record replay + TDMS export + absolute time screenshot ----
    const QVector<SmbRecordInfo> wd7104Recs = listSmbRecords(dataDir.filePath(QStringLiteral("v2_wd7104_sample")));
    CHECK(wd7104Recs.size() == 2);
    SmbRecordInfo rec1Info, rec2Info;
    for (const auto &r : wd7104Recs) {
        if (r.recordId == 1) rec1Info = r;
        else if (r.recordId == 2) rec2Info = r;
    }
    CHECK(rec1Info.recordId == 1 && rec2Info.recordId == 2);
    CHECK(rec1Info.boardModel == QStringLiteral("WD7104"));
    CHECK(rec1Info.cardRange == FRAME_CARD_RANGE_WD7104);
    CHECK(rec1Info.sampleRate == 125000000u);
    CHECK(rec1Info.channelImpedanceOhm[0] == 50u);
    CHECK(std::fabs(rec1Info.channelScaleVPerLsb(0) - (1.2376 / 32768.0)) < 1e-12);
    CHECK(rec1Info.channelCoupling[1] == QStringLiteral("GND"));
    CHECK(rec1Info.channelImpedanceOhm[1] == 1000000u);

    const SmbReplayRecording rec1 = openSmbReplay(rec1Info);
    CHECK(rec1.error.isEmpty() && rec1.hasAbsoluteTime() && rec1.totalPoints > 0);
    CHECK(rec1.info.boardModel == QStringLiteral("WD7104"));
    const QString tdmsPath = outDir.filePath(QStringLiteral("wd7104_export.tdms"));
    CHECK(exportSmbRangeTdms(rec1, tdmsPath, 0, rec1.totalPoints, rec1.info.channelMask).isEmpty());

    const QVector<quint32> rounds = listSmbTriggerRounds(rec2Info);
    CHECK(rounds.size() >= 2);
    const SmbReplayRecording rec2r1 = openSmbReplay(rec2Info, 1);
    CHECK(rec2r1.error.isEmpty() && rec2r1.totalPoints == 4096 && rec2r1.roundMeta.valid);
    const SmbReplayRecording rec2r2 = openSmbReplay(rec2Info, 2);
    CHECK(rec2r2.error.isEmpty() && rec2r2.totalPoints == 4096 && rec2r2.roundMeta.valid);

    auto *panel = w.recordReplayPanel();
    auto *plot = w.replayPlotArea()->activeWidget();
    CHECK(w.openStoredRecordAt(dataDir.filePath(QStringLiteral("v2_wd7104_sample/1")), 0, true));
    CHECK(waitFor([&]() { return plot->replayRecord() && plot->replayRecord()->info.recordId == 1; }));
    CHECK(waitFor([&]() { return !plot->recordWindow().spans.isEmpty(); }));
    CHECK(panel->absoluteTimeButton()->isEnabled());
    panel->absoluteTimeButton()->click();
    CHECK(plot->isAbsoluteTimeMode());
    QCoreApplication::processEvents();
    const QPixmap replayShot = w.grab();
    CHECK(!replayShot.isNull() && replayShot.save(outDir.filePath(QStringLiteral("wd7104_v2_replay.png"))));
}

void testDualBoardSwitchPresetAndStandalone(const QDir &outDir)
{
    MockBoardServer mock(outDir.filePath(QStringLiteral("mock_share_switch")));
    mock.enableDualBoardFeatures = true;
    mock.availableBoardsMask = FRAME_BOARD_MASK_WD6522 | FRAME_BOARD_MASK_WD7104;
    mock.isWd7104 = false;

    mock.activeCfg6522 = {};
    mock.activeCfg6522.board_id = FRAME_BOARD_ID_WD6522;
    mock.activeCfg6522.default_board_id = FRAME_BOARD_ID_WD6522;
    mock.activeCfg6522.flags = FRAME_ACTIVE_FLAG_PRESET_SAVED;
    mock.activeCfg6522.acq_mode = 1;
    mock.activeCfg6522.sample_rate_hz = 500000u;
    mock.activeCfg6522.channel_mask = 0x3u;
    for (int i = 0; i < 32; ++i) mock.activeCfg6522.range_code[i] = FRAME_RANGE_5V;

    mock.activeCfg7104 = {};
    mock.activeCfg7104.board_id = FRAME_BOARD_ID_WD7104;
    mock.activeCfg7104.default_board_id = FRAME_BOARD_ID_WD7104;
    mock.activeCfg7104.flags = FRAME_ACTIVE_FLAG_PRESET_SAVED;
    mock.activeCfg7104.acq_mode = 1;
    mock.activeCfg7104.sample_rate_hz = 25000000u;
    mock.activeCfg7104.channel_mask = 0x1u;
    mock.activeCfg7104.imp_50ohm_mask = 0x1u;
    for (int i = 0; i < 32; ++i) mock.activeCfg7104.range_code[i] = FRAME_RANGE_10V;
    mock.activeCfg7104.range_code[0] = FRAME_RANGE_1V;

    QSettings().setValue(QStringLiteral("network/address"), QStringLiteral("127.0.0.1"));
    QSettings().setValue(QStringLiteral("network/port"), mock.server.serverPort());
    QSettings().setValue(QStringLiteral("network/share"), mock.shareRoot);

    MainWindow w;
    w.resize(1366, 860);
    w.show();

    CHECK(waitFor([&]() {
        return w.hasBoardCaps() &&
               w.connectedBoardId() == FRAME_BOARD_ID_WD6522 &&
               mock.hasCmd(CMD_QUERY_ACTIVE_CFG) &&
               std::fabs(w.selectedSampleRateHz() - 500000.0) < 0.5;
    }));
    CHECK(w.board6522Button() && w.board6522Button()->isVisible() && w.board6522Button()->isChecked());
    CHECK(w.board7104Button() && w.board7104Button()->isVisible() && w.board7104Button()->isEnabled());
    CHECK(!w.board6522Button()->text().contains(QStringLiteral("6522")) &&
          !w.board6522Button()->toolTip().contains(QStringLiteral("6522")));
    CHECK(!w.board7104Button()->text().contains(QStringLiteral("7104")) &&
          !w.board7104Button()->toolTip().contains(QStringLiteral("7104")));
    CHECK(w.saveOfflineDefaultButton() && w.saveOfflineDefaultButton()->isVisible() && w.saveOfflineDefaultButton()->isEnabled());
    CHECK(w.channelSidebar()->treeWidget()->topLevelItemCount() == 32);
    CHECK(w.model()->isChannelEnabled(0) && w.model()->isChannelEnabled(1) && !w.model()->isChannelEnabled(2));
    CHECK(std::fabs(w.model()->channel(0).configuredRangeV - 5.0) < 0.05);

    QCoreApplication::processEvents();
    const QPixmap shot6522 = w.grab();
    CHECK(!shot6522.isNull() && shot6522.save(outDir.filePath(QStringLiteral("dual_card_6522_ui.png"))));

    // Switch WD6522 -> WD7104 in single window
    mock.clearLog();
    w.board7104Button()->click();
    CHECK(waitFor([&]() {
        return w.connectedBoardId() == FRAME_BOARD_ID_WD7104 &&
               mock.hasCmd(CMD_SELECT_BOARD) &&
               mock.hasCmd(CMD_QUERY_ACTIVE_CFG) &&
               std::fabs(w.selectedSampleRateHz() - 25000000.0) < 0.5;
    }));
    CHECK(w.board7104Button()->isChecked() && !w.board6522Button()->isChecked());
    CHECK(w.channelSidebar()->treeWidget()->topLevelItemCount() == 4);
    CHECK(w.model()->isChannelImp50Ohm(0));
    CHECK(std::fabs(w.model()->channel(0).configuredRangeV - 1.0) < 0.02);

    QCoreApplication::processEvents();
    const QPixmap shot7104 = w.grab();
    CHECK(!shot7104.isNull() && shot7104.save(outDir.filePath(QStringLiteral("dual_card_switch_ui.png"))));

    // Explicit Save Offline Default (0x6F)
    mock.clearLog();
    w.saveOfflineDefaultButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_SAVE_DEFAULT_CFG); }));
    CHECK(mock.hasCmd(CMD_SET_CH_CFG));
    CHECK(mock.hasCmd(CMD_SET_CH_FRONTEND));
    CHECK(mock.hasCmd(CMD_SET_SAMPLE_RATE_HZ));
    CHECK(mock.hasCmd(CMD_SET_MODULE_CFG));

    // Simulate physical switch STA_Coll active standalone recording reported by 0x70
    mock.activeCfg7104.flags = FRAME_ACTIVE_FLAG_RUNNING | FRAME_ACTIVE_FLAG_STANDALONE |
                               FRAME_ACTIVE_FLAG_PRESET_SAVED | FRAME_ACTIVE_FLAG_STA_COLL_LOW;
    mock.activeCfg7104.active_record_id = 777;
    mock.clearLog();
    w.commManager()->sendQueryActiveCfg();
    CHECK(waitFor([&]() { return w.isStandaloneRecordingActive(); }));
    CHECK(w.standaloneStatusBadge()->isVisible());
    CHECK(w.standaloneStatusBadge()->text().contains(QStringLiteral("777")));
    CHECK(!w.board6522Button()->isEnabled());
    CHECK(!w.saveOfflineDefaultButton()->isEnabled());

    // Stopping from upper computer sends CMD_STOP_ACQ and clears standalone lock
    w.quickBar()->runButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_STOP_ACQ); }));
    CHECK(waitFor([&]() { return !w.isStandaloneRecordingActive(); }));
    CHECK(!w.standaloneStatusBadge()->isVisible());
    CHECK(w.saveOfflineDefaultButton()->isEnabled());

    // Regression: switching WD7104 (AC/DC supported) -> real DC-only WD6522 (no AC/DC cap)
    // must clear TcpCommManager::supportsHardwareCoupling() so acquisition / save-default never sends 0x66.
    CHECK(w.commManager()->supportsHardwareCoupling());
    mock.wd6522SupportsAcDc = false;
    mock.clearLog();
    w.board6522Button()->click();
    CHECK(waitFor([&]() {
        return w.connectedBoardId() == FRAME_BOARD_ID_WD6522 &&
               mock.hasCmd(CMD_SELECT_BOARD) &&
               mock.hasCmd(CMD_QUERY_ACTIVE_CFG);
    }));
    CHECK(!w.commManager()->supportsHardwareCoupling());

    mock.clearLog();
    w.saveOfflineDefaultButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_SAVE_DEFAULT_CFG); }));
    CHECK(!mock.hasCmd(CMD_SET_CH_COUPLING));

    mock.clearLog();
    w.quickBar()->runButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_START_ACQ); }));
    CHECK(!mock.hasCmd(CMD_SET_CH_COUPLING));
    w.quickBar()->runButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_STOP_ACQ); }));

    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));
}

void testHostTelemetryPanel(const QDir &outDir)
{
    MockBoardServer mock(outDir.filePath(QStringLiteral("mock_share_telemetry")));
    mock.isWd7104 = true;
    mock.enableHostTelemetry = true;
    mock.enableHostControl = true;
    mock.mockTelemetry.flags =
        FRAME_TELEMETRY_FLAG_SOC_TEMP_VALID |
        FRAME_TELEMETRY_FLAG_MAX_TEMP_VALID |
        FRAME_TELEMETRY_FLAG_NVME_TEMP_VALID |
        FRAME_TELEMETRY_FLAG_CPU_USAGE_VALID |
        FRAME_TELEMETRY_FLAG_LOAD_VALID |
        FRAME_TELEMETRY_FLAG_MEM_VALID |
        FRAME_TELEMETRY_FLAG_UPTIME_VALID |
        FRAME_TELEMETRY_FLAG_TOTAL_TIME_VALID;
    mock.mockTelemetry.soc_temp_01c = 542;    // 54.2 C
    mock.mockTelemetry.max_temp_01c = 615;    // 61.5 C
    mock.mockTelemetry.nvme_temp_01c = 440;   // 44.0 C
    mock.mockTelemetry.cpu_usage_01pct = 235; // 23.5%
    mock.mockTelemetry.load_1m_x100 = 125;
    mock.mockTelemetry.load_5m_x100 = 95;
    mock.mockTelemetry.load_15m_x100 = 80;
    mock.mockTelemetry.cpu_cores = 8;
    mock.mockTelemetry.mem_total_mib = 7936;
    mock.mockTelemetry.mem_used_mib = 1536;
    mock.mockTelemetry.boot_uptime_s = 7325;
    mock.mockTelemetry.service_uptime_s = 3610;
    mock.mockTelemetry.total_usage_s = 90120;
    mock.mockTelemetry.boot_count = 12;

    QSettings().setValue(QStringLiteral("network/address"), QStringLiteral("127.0.0.1"));
    QSettings().setValue(QStringLiteral("network/port"), mock.server.serverPort());
    QSettings().setValue(QStringLiteral("network/share"), mock.shareRoot);

    MainWindow w;
    w.resize(1366, 860);
    w.show();

    // 1. Automatic 0x71 telemetry query on connect
    CHECK(waitFor([&]() {
        return w.hasBoardCaps() &&
               mock.hasCmd(CMD_QUERY_HOST_TELEMETRY) &&
               w.storageController()->lastHostTelemetry().valid;
    }));
    QToolButton *statusBtn = w.storageStatusButton();
    CHECK(statusBtn != nullptr);
    CHECK(statusBtn->text().contains(QStringLiteral("54.2℃")));
    CHECK(statusBtn->text().contains(QStringLiteral("CPU 24%")));
    CHECK(statusBtn->toolTip().contains(QStringLiteral("SoC 54.2 ℃")));
    CHECK(statusBtn->toolTip().contains(QStringLiteral("硬盘 44.0 ℃")));
    CHECK(statusBtn->toolTip().contains(QStringLiteral("累计使用")));
    CHECK(statusBtn->toolTip().contains(QStringLiteral("12 次")));
    // Adaptive polling: 10s when dialog closed & idle
    CHECK(w.telemetryPollIntervalMs() == 10000);

    // 2. Open unified "下位机状态与容量" dialog & verify rendered details
    statusBtn->click();
    QCoreApplication::processEvents();
    auto *dlg = w.findChild<QDialog *>(QStringLiteral("deviceStatusAndStorageDialog"));
    CHECK(dlg != nullptr && dlg->isVisible());
    // Adaptive polling: accelerates to 3s while dialog is visible
    CHECK(w.telemetryPollIntervalMs() == 3000);
    QString allLabelText;
    for (QLabel *lbl : dlg->findChildren<QLabel *>()) {
        allLabelText += lbl->text() + QLatin1Char('\n');
    }
    CHECK(allLabelText.contains(QStringLiteral("54.2 ℃")));
    CHECK(allLabelText.contains(QStringLiteral("61.5 ℃")));
    CHECK(allLabelText.contains(QStringLiteral("44.0 ℃")));
    CHECK(allLabelText.contains(QStringLiteral("1.25")));
    CHECK(allLabelText.contains(QStringLiteral("8 核")));
    CHECK(allLabelText.contains(QStringLiteral("12 次")));
    CHECK(!allLabelText.contains(QStringLiteral("WD7104")));
    auto *restartBtn = dlg->findChild<QPushButton *>(QStringLiteral("restartLowerServiceBtn"));
    auto *rebootBtn = dlg->findChild<QPushButton *>(QStringLiteral("forceRebootLowerBtn"));
    CHECK(restartBtn != nullptr && restartBtn->isVisible() && restartBtn->isEnabled());
    CHECK(rebootBtn != nullptr && rebootBtn->isVisible() && rebootBtn->isEnabled());
    CHECK(w.restartLowerServiceAction() && w.restartLowerServiceAction()->isEnabled());
    CHECK(w.forceRebootLowerHostAction() && w.forceRebootLowerHostAction()->isEnabled());
    const QPixmap dlgShot = dlg->grab();
    CHECK(!dlgShot.isNull() && dlgShot.save(outDir.filePath(QStringLiteral("host_telemetry_dialog.png"))));

    // 3. Hot temperature warning escalates UI severity color & text
    mock.mockTelemetry.soc_temp_01c = 865; // 86.5 C (>= 85 C alert)
    mock.mockTelemetry.max_temp_01c = 865;
    mock.clearLog();
    w.commManager()->sendQueryHostTelemetry();
    CHECK(waitFor([&]() {
        return w.storageController()->lastHostTelemetry().raw.soc_temp_01c == 865;
    }));
    CHECK(statusBtn->text().contains(QStringLiteral("86.5℃")));
    CHECK(statusBtn->styleSheet().contains(QStringLiteral("#F07178")));
    // Verify dialog close drops back to 10s and reopen returns to 3s
    dlg->hide();
    QCoreApplication::processEvents();
    CHECK(w.telemetryPollIntervalMs() == 10000);
    dlg->show();
    QCoreApplication::processEvents();
    CHECK(w.telemetryPollIntervalMs() == 3000);

    // 3b. Remote restart service (0x72 action=1) -> ACK, transitions to Reconnecting, auto-reconnects
    mock.clearLog();
    w.requestHostControl(FRAME_HOST_CONTROL_RESTART_SERVICE, true);
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_HOST_CONTROL); }));
    {
        const QByteArray payload = mock.lastPayload(CMD_HOST_CONTROL);
        CHECK(payload.size() == int(sizeof(host_control_req_t)));
        host_control_req_t req{};
        std::memcpy(&req, payload.constData(), sizeof(req));
        CHECK(qFromLittleEndian(req.magic) == FRAME_HOST_CONTROL_MAGIC);
        CHECK(req.action == FRAME_HOST_CONTROL_RESTART_SERVICE);
        CHECK(req.flags == 0u && qFromLittleEndian(req.reserved) == 0u);
    }
    CHECK(waitFor([&]() {
        return w.commManager()->connectionState() == TcpCommManager::Reconnecting;
    }, 3000));
    CHECK(!restartBtn->isEnabled() && !rebootBtn->isEnabled());
    CHECK(!w.restartLowerServiceAction()->isEnabled() && !w.forceRebootLowerHostAction()->isEnabled());
    // Wait for automatic reconnect after peer restart (~2.5s)
    CHECK(waitFor([&]() {
        return w.commManager()->isConnected() && w.hasBoardCaps();
    }, 8000));
    CHECK(restartBtn->isEnabled() && rebootBtn->isEnabled());

    // 3c. Remote force reboot (0x72 action=2) -> ACK, transitions to Reconnecting
    mock.clearLog();
    w.requestHostControl(FRAME_HOST_CONTROL_FORCE_REBOOT, true);
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_HOST_CONTROL); }));
    {
        const QByteArray payload = mock.lastPayload(CMD_HOST_CONTROL);
        CHECK(payload.size() == int(sizeof(host_control_req_t)));
        host_control_req_t req{};
        std::memcpy(&req, payload.constData(), sizeof(req));
        CHECK(qFromLittleEndian(req.magic) == FRAME_HOST_CONTROL_MAGIC);
        CHECK(req.action == FRAME_HOST_CONTROL_FORCE_REBOOT);
    }
    CHECK(waitFor([&]() {
        return w.commManager()->connectionState() == TcpCommManager::Reconnecting;
    }, 3000));
    dlg->close();
    QCoreApplication::processEvents();

    // 4. Disconnect clears live telemetry state & disables host control
    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));
    CHECK(!w.storageController()->lastHostTelemetry().valid);
    CHECK(!statusBtn->text().contains(QStringLiteral("86.5℃")));
    CHECK(!w.restartLowerServiceAction()->isEnabled() && !w.forceRebootLowerHostAction()->isEnabled());

    // 5. Legacy lower computer without HOST_TELEMETRY / HOST_CONTROL never gets 0x71 or 0x72
    mock.enableHostTelemetry = false;
    mock.enableHostControl = false;
    mock.clearLog();
    w.commManager()->connectToDevice(QHostAddress::LocalHost, mock.server.serverPort());
    CHECK(waitFor([&]() { return w.hasBoardCaps(); }));
    QElapsedTimer settle;
    settle.start();
    while (settle.elapsed() < 150) {
        QCoreApplication::processEvents();
        QThread::msleep(10);
    }
    CHECK(!mock.hasCmd(CMD_QUERY_HOST_TELEMETRY));
    CHECK(w.storageController()->lastHostTelemetry().unsupported);
    CHECK(!w.storageController()->lastHostTelemetry().valid);
    CHECK(!w.restartLowerServiceAction()->isEnabled() && !w.forceRebootLowerHostAction()->isEnabled());
    w.requestHostControl(FRAME_HOST_CONTROL_FORCE_REBOOT, true);
    CHECK(!mock.hasCmd(CMD_HOST_CONTROL));

    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));
}

void testFixedMemDepthAndT0Anchor(const QDir &outDir)
{
    MockBoardServer mock(outDir.filePath(QStringLiteral("mock_share_memdepth")));
    mock.isWd7104 = true;

    QSettings().setValue(QStringLiteral("network/address"), QStringLiteral("127.0.0.1"));
    QSettings().setValue(QStringLiteral("network/port"), mock.server.serverPort());
    QSettings().setValue(QStringLiteral("network/share"), mock.shareRoot);

    MainWindow w;
    w.resize(1366, 860);
    w.show();

    CHECK(waitFor([&]() { return w.hasBoardCaps() && w.connectedBoardId() == FRAME_BOARD_ID_WD7104; }));
    auto *sidebar = w.channelSidebar();
    for (int ch = 0; ch < 4; ++ch) {
        QTreeWidgetItem *item = sidebar->treeWidget()->topLevelItem(ch);
        CHECK(item != nullptr);
        item->setCheckState(0, Qt::Checked);
    }
    w.sampleRateCombo()->setCurrentIndex(0); // 125 MHz
    CHECK(std::fabs(w.selectedSampleRateHz() - 125000000.0) < 0.5);
    if (w.archiveToggleButton()->isChecked()) w.archiveToggleButton()->click();
    emit w.liveParamPanel()->autoRollToggled(false);
    QCoreApplication::processEvents();

    auto runSingleAndReadModule = [&]() -> module_cfg_t {
        mock.clearLog();
        w.quickBar()->singleButton()->click();
        CHECK(waitFor([&]() { return mock.hasCmd(CMD_START_ACQ); }));
        CHECK(mock.hasCmd(CMD_SET_MODULE_CFG));
        const QByteArray mc = mock.lastPayload(CMD_SET_MODULE_CFG);
        CHECK(mc.size() >= int(sizeof(module_cfg_t)));
        module_cfg_t cfg{};
        std::memcpy(&cfg, mc.constData(), sizeof(cfg));
        cfg.sample_len_k = qFromLittleEndian(cfg.sample_len_k);
        cfg.post_trg_k = qFromLittleEndian(cfg.post_trg_k);
        w.quickBar()->runButton()->click();
        CHECK(waitFor([&]() { return !w.isRunning(); }));
        return cfg;
    };

    const int idxLeft10 = w.trigPosCombo()->findData(10);
    const int idxRight90 = w.trigPosCombo()->findData(90);
    const int idxAuto = w.memDepthCombo()->findData(0);
    const int idx16M = w.memDepthCombo()->findData(16384);
    CHECK(idxLeft10 >= 0 && idxRight90 >= 0 && idxAuto >= 0 && idx16M >= 0);

    // 1. Auto depth + T0 left 10% + wide timebase 200 ms/div (2000 ms >> board max 268 ms on 32767K mock)
    // Must clamp at max_sample_len_k (32767) AND stay anchored at T0 (~10% pre-trigger, NEVER positive!)
    w.memDepthCombo()->setCurrentIndex(idxAuto);
    w.trigPosCombo()->setCurrentIndex(idxLeft10);
    w.livePlotArea()->activeWidget()->setTimeScaleMs(200.0);
    w.livePlotArea()->activeWidget()->resetHorizontalPositionToReference();
    QCoreApplication::processEvents();
    {
        const module_cfg_t cfg = runSingleAndReadModule();
        CHECK(cfg.acq_mode == 0);
        CHECK(cfg.sample_len_k == 32767u);
        CHECK(cfg.post_trg_k < 0);
        CHECK(std::abs(cfg.post_trg_k - (-3277)) <= 2);
    }

    // 2. Fixed depth 16M + T0 left 10% + wide timebase 200 ms/div (2000 ms >> 134.2 ms)
    // Must strictly cap at 16384 K (NOT balloon to 32767 K) AND anchor at T0 (~10% pre-trigger = -1638 K)
    w.memDepthCombo()->setCurrentIndex(idx16M);
    w.trigPosCombo()->setCurrentIndex(idxLeft10);
    w.livePlotArea()->activeWidget()->setTimeScaleMs(200.0);
    w.livePlotArea()->activeWidget()->resetHorizontalPositionToReference();
    QCoreApplication::processEvents();
    {
        const module_cfg_t cfg = runSingleAndReadModule();
        CHECK(cfg.sample_len_k == 16384u);
        CHECK(cfg.post_trg_k < 0);
        CHECK(std::abs(cfg.post_trg_k - (-1638)) <= 2);
    }

    // 3. Fixed depth 16M + T0 right 90% + wide timebase 200 ms/div
    // Must stay 16384 K AND anchor at T0 (~90% pre-trigger = -14746 K)
    w.trigPosCombo()->setCurrentIndex(idxRight90);
    w.livePlotArea()->activeWidget()->setTimeScaleMs(200.0);
    w.livePlotArea()->activeWidget()->resetHorizontalPositionToReference();
    QCoreApplication::processEvents();
    {
        const module_cfg_t cfg = runSingleAndReadModule();
        CHECK(cfg.sample_len_k == 16384u);
        CHECK(cfg.post_trg_k < 0);
        CHECK(std::abs(cfg.post_trg_k - (-14746)) <= 2);
    }

    // 4. Fixed depth 16M + T0 left 10% + narrow timebase 1 ms/div (10 ms < 134.2 ms)
    // Must preserve strict 16M floor (16384 K) AND cover [-1 ms, +9 ms] with T0 inside
    w.trigPosCombo()->setCurrentIndex(idxLeft10);
    w.livePlotArea()->activeWidget()->setTimeScaleMs(1.0);
    w.livePlotArea()->activeWidget()->resetHorizontalPositionToReference();
    QCoreApplication::processEvents();
    {
        const module_cfg_t cfg = runSingleAndReadModule();
        CHECK(cfg.sample_len_k == 16384u);
        CHECK(cfg.post_trg_k <= -122);
        CHECK(cfg.post_trg_k + int(cfg.sample_len_k) >= 1099);
    }

    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));
}

void testStorageTriggerOffsetControls(const QDir &outDir)
{
    std::printf("[TEST] Storage triggered mode duration & trigger offset controls\n");
    QSettings().clear();
    QSettings().sync();

    MockBoardServer mock(outDir.filePath(QStringLiteral("mock_share_storage_offset")));
    mock.isWd7104 = true;

    QSettings().setValue(QStringLiteral("network/address"), QStringLiteral("127.0.0.1"));
    QSettings().setValue(QStringLiteral("network/port"), mock.server.serverPort());
    QSettings().setValue(QStringLiteral("network/share"), mock.shareRoot);

    MainWindow w;
    w.resize(1366, 860);
    w.show();
    CHECK(waitFor([&]() {
        return w.commManager()->isConnected() &&
               w.hasBoardCaps() &&
               w.connectedBoardId() == FRAME_BOARD_ID_WD7104;
    }));
    QCoreApplication::processEvents();

    auto *recBtn = w.findChild<QPushButton *>(QStringLiteral("storageMode"));
    auto *stTrigBtn = w.findChild<QPushButton *>(QStringLiteral("storageAcqTriggered"));
    auto *durSpin = w.findChild<QDoubleSpinBox *>(QStringLiteral("captureDuration"));
    auto *offSpin = w.findChild<QDoubleSpinBox *>(QStringLiteral("triggerOffset"));
    auto *srCombo = w.findChild<QComboBox *>(QStringLiteral("sampleRateCombo"));
    CHECK(recBtn && stTrigBtn && durSpin && offSpin && srCombo);

    // Select 25 MHz while still in scope mode (unitMs = 0.04096 ms)
    int idx25M = -1;
    for (int i = 0; i < srCombo->count(); ++i) {
        if (std::fabs(srCombo->itemData(i, Qt::UserRole).toDouble() - 25e6) < 1.0) {
            idx25M = i;
            break;
        }
    }
    CHECK(idx25M >= 0);
    srCombo->setCurrentIndex(idx25M);
    QCoreApplication::processEvents();

    // Switch Scope -> Storage -> Triggered without touching duration or sample rate:
    // negative trigger offset MUST be immediately available (never stuck at Qt default 0.0).
    recBtn->click();
    stTrigBtn->click();
    QCoreApplication::processEvents();
    CHECK(offSpin->minimum() < -1.0);
    CHECK(offSpin->maximum() > 1.0);

    // Set duration = 2.050 ms at 25 MHz (unitMs = 0.04096 ms -> length = 51 units)
    durSpin->setValue(2.050);
    QCoreApplication::processEvents();
    CHECK(std::fabs(offSpin->minimum() - (-2.048)) < 1e-4);
    CHECK(std::fabs(offSpin->maximum() - 2.088) < 1e-4);
    CHECK(std::fabs(offSpin->singleStep() - 0.1) < 1e-6);
    CHECK(std::fabs(durSpin->singleStep() - 0.2) < 1e-6);

    // Clean grid-aligned stepping off non-round bounds & passing cleanly through 0.000
    offSpin->setValue(-2.048);
    offSpin->stepBy(1);
    CHECK(std::fabs(offSpin->value() - (-2.0)) < 1e-6);
    offSpin->setValue(-0.041);
    offSpin->stepBy(1);
    CHECK(std::fabs(offSpin->value()) < 1e-6);
    offSpin->stepBy(-1);
    CHECK(std::fabs(offSpin->value() - (-0.1)) < 1e-6);

    // Unfocused wheel event must NOT modify trigger offset
    offSpin->setValue(-1.0);
    offSpin->clearFocus();
    if (QWidget *fw = QApplication::focusWidget()) fw->clearFocus();
    QCoreApplication::processEvents();
    {
        QWheelEvent we(QPointF(10, 10), offSpin->mapToGlobal(QPoint(10, 10)),
                       QPoint(0, 0), QPoint(0, 120),
                       Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(offSpin, &we);
        CHECK(!we.isAccepted());
        CHECK(std::fabs(offSpin->value() - (-1.0)) < 1e-6);
    }

    // Focus/edit stability: 3-second active-cfg poll + plot zoom/pan must NOT clobber uncommitted typing
    QLineEdit *offEdit = offSpin->findChild<QLineEdit *>();
    CHECK(offEdit != nullptr);
    offSpin->setFocus();
    offEdit->setFocus();
    QCoreApplication::processEvents();
    offEdit->setText(QStringLiteral("-0.7 ms"));
    offEdit->setModified(true);
    const QString typedText = offEdit->text();
    CHECK(typedText.startsWith(QStringLiteral("-0.7")));

    mock.clearLog();
    w.commManager()->sendQueryActiveCfg();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_QUERY_ACTIVE_CFG); }));
    // Give TCP response loop time to process CMD_QUERY_ACTIVE_CFG reply
    QThread::msleep(60);
    QCoreApplication::processEvents();
    w.livePlotArea()->activeWidget()->setTimeScaleMs(5.0);
    w.livePlotArea()->activeWidget()->setTimeScaleMs(0.2);
    QCoreApplication::processEvents();
    if (offEdit->text() != typedText) {
        std::fprintf(stderr, "[DEBUG] offEdit changed: '%s' -> '%s' (hasFocus=%d)\n",
                     typedText.toUtf8().constData(), offEdit->text().toUtf8().constData(),
                     int(offSpin->hasFocus() || offEdit->hasFocus()));
    }
    CHECK(offEdit->text() == typedText);
    CHECK(std::fabs(offSpin->value() - (-1.0)) < 1e-6);

    // Finish edit and verify negative post_trg_k reaches hardware on single capture
    offSpin->clearFocus();
    offSpin->setValue(-1.0);
    QCoreApplication::processEvents();
    if (w.archiveToggleButton()->isChecked()) w.archiveToggleButton()->click();
    QCoreApplication::processEvents();

    mock.clearLog();
    w.quickBar()->singleButton()->click();
    CHECK(waitFor([&]() { return mock.hasCmd(CMD_START_ACQ); }));
    CHECK(mock.hasCmd(CMD_SET_MODULE_CFG));
    {
        const QByteArray mc = mock.lastPayload(CMD_SET_MODULE_CFG);
        CHECK(mc.size() >= int(sizeof(module_cfg_t)));
        module_cfg_t cfg{};
        std::memcpy(&cfg, mc.constData(), sizeof(cfg));
        cfg.sample_len_k = qFromLittleEndian(cfg.sample_len_k);
        cfg.post_trg_k = qFromLittleEndian(cfg.post_trg_k);
        CHECK(cfg.acq_mode == 0);
        CHECK(cfg.sample_len_k == 51u);
        CHECK(cfg.post_trg_k == -24);
    }
    w.quickBar()->runButton()->click();
    CHECK(waitFor([&]() { return !w.isRunning(); }));

    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));
    w.hide();
}

void testLongCaptureRingPreservesTrigger(const QDir &outDir)
{
    std::printf("[TEST] >1M finite capture preserves ring capacity and full waveform across T0\n");
    QSettings().clear();
    QSettings().sync();

    MockBoardServer mock(outDir.filePath(QStringLiteral("mock_share_long_ring")));
    mock.isWd7104 = true;
    mock.streamFiniteUpload = true;

    QSettings().setValue(QStringLiteral("network/address"), QStringLiteral("127.0.0.1"));
    QSettings().setValue(QStringLiteral("network/port"), mock.server.serverPort());
    QSettings().setValue(QStringLiteral("network/share"), mock.shareRoot);

    MainWindow w;
    w.resize(1366, 860);
    w.show();
    CHECK(waitFor([&]() {
        return w.commManager()->isConnected() &&
               w.hasBoardCaps() &&
               w.connectedBoardId() == FRAME_BOARD_ID_WD7104;
    }));
    QCoreApplication::processEvents();

    // Configure 1 channel, 125 MHz, fixed depth 2M (2048 K = 2,097,152 pts > 1M!), T0 right 90%
    // so T0 sits at ~1.88M (far past the 1M ring mark!).
    auto *sidebar = w.channelSidebar();
    for (int ch = 0; ch < 4; ++ch) {
        QTreeWidgetItem *item = sidebar->treeWidget()->topLevelItem(ch);
        CHECK(item != nullptr);
        item->setCheckState(0, ch == 0 ? Qt::Checked : Qt::Unchecked);
    }
    w.sampleRateCombo()->setCurrentIndex(0); // 125 MHz
    if (w.archiveToggleButton()->isChecked()) w.archiveToggleButton()->click();
    emit w.liveParamPanel()->autoRollToggled(false);
    const int idx2M = w.memDepthCombo()->findData(2048);
    const int idxRight90 = w.trigPosCombo()->findData(90);
    CHECK(idx2M >= 0 && idxRight90 >= 0);
    w.memDepthCombo()->setCurrentIndex(idx2M);
    w.trigPosCombo()->setCurrentIndex(idxRight90);
    w.livePlotArea()->activeWidget()->setTimeScaleMs(20.0); // 200 ms > 16.77 ms -> clamped at 2M, T0 at 90%
    w.livePlotArea()->activeWidget()->resetHorizontalPositionToReference();
    w.model()->setTrigMode(TrigMode::Channel);
    w.model()->setTrigSource(0);
    w.model()->setTrigEdge(TrigEdge::Rising);
    w.model()->setTrigLevel(0.0);
    QCoreApplication::processEvents();

    mock.clearLog();
    w.quickBar()->singleButton()->click();
    CHECK(waitFor([&]() {
        return !w.isRunning() && w.model()->completedCapture().received == 2097152;
    }, 10000));

    // Ring MUST NOT have been shrunk back to 1M (1,048,576) by TcpCommManager::handleDataUpload()!
    const auto &ch0 = w.model()->channel(0);
    CHECK(ch0.ring != nullptr);
    CHECK(ch0.ring->capacity() >= 2097152u);
    CHECK(ch0.samples.size() == 2097152);
    CHECK(ch0.samples.first() == -10000);
    CHECK(ch0.samples.last() == 10000);

    const auto &cap = w.model()->completedCapture();
    CHECK(cap.points == 2097152);
    CHECK(cap.received == 2097152);
    // Rising edge at trigger.point (~1,887,232, well past 1M!) must be intact and aligned on T0
    CHECK(cap.triggerPoint > 1500000 && cap.triggerPoint < 2000000);
    CHECK(std::fabs(cap.triggerPointExact - double(cap.triggerPoint)) <= 2.0);
    CHECK(ch0.samples.at(int(cap.triggerPoint) - 1) == -10000);
    CHECK(ch0.samples.at(int(cap.triggerPoint)) == 10000);

    w.commManager()->disconnectFromDevice();
    CHECK(waitFor([&]() { return !w.commManager()->isConnected(); }));
    w.hide();
}

void testHighRateFrequencyMeasurement()
{
    std::printf("[TEST] High-rate frequency measurement (default View + adaptive Recent + slow-edge 50%% crossing)...\n");

    // 1. MeasurePanel defaults to "当前视窗" (MeasureTableMode::View)
    MeasurePanel panel;
    CHECK(panel.tableMode() == MeasureTableMode::View);
    CHECK(panel.rangeCombo() != nullptr);
    CHECK(panel.rangeCombo()->currentIndex() == int(MeasureTableMode::View));

    // 2. WaveformWidget::recentMeasurePointCount scales linearly to 10 ms (clamped [10K, 1M])
    CHECK(WaveformWidget::recentMeasurePointCount(0.0) == 10000ULL);
    CHECK(WaveformWidget::recentMeasurePointCount(500000.0) == 10000ULL);
    CHECK(WaveformWidget::recentMeasurePointCount(1000000.0) == 10000ULL);
    CHECK(WaveformWidget::recentMeasurePointCount(5000000.0) == 50000ULL);
    CHECK(WaveformWidget::recentMeasurePointCount(10000000.0) == 100000ULL);
    CHECK(WaveformWidget::recentMeasurePointCount(50000000.0) == 500000ULL);
    CHECK(WaveformWidget::recentMeasurePointCount(100000000.0) == 1000000ULL);
    CHECK(WaveformWidget::recentMeasurePointCount(125000000.0) == 1048576ULL);

    WaveformWidget plot(nullptr);
    const auto r10 = plot.pointRange(WaveformWidget::MeasureRange::Recent, 2000000ULL, 10000000.0);
    CHECK(r10.first == 1900000ULL && r10.end == 2000000ULL);
    const auto r125 = plot.pointRange(WaveformWidget::MeasureRange::Recent, 2000000ULL, 125000000.0);
    CHECK(r125.first == 2000000ULL - 1048576ULL && r125.end == 2000000ULL);

    // 3. 1 kHz sine wave at 10 MHz and 125 MHz measured over MeasureRange::Recent
    constexpr double kTwoPi = 6.28318530717958647692;
    const quint32 fastWidthMask = (1u << int(MeasureMetric::Freq)) |
                                  (1u << int(MeasureMetric::Period)) |
                                  (1u << int(MeasureMetric::PosWidth)) |
                                  (1u << int(MeasureMetric::NegWidth)) |
                                  (1u << int(MeasureMetric::Duty));
    const double rates[] = {10000000.0, 125000000.0};
    for (double rate : rates) {
        const int totalPts = (rate > 50000000.0) ? 1100000 : 200000;
        QVector<qint16> raw(totalPts);
        for (int i = 0; i < totalPts; ++i) {
            const double ph = kTwoPi * 1000.0 * double(i) / rate;
            raw[i] = static_cast<qint16>(std::llround(16000.0 * std::sin(ph)));
        }
        const auto pr = plot.pointRange(WaveformWidget::MeasureRange::Recent, quint64(totalPts), rate);
        CHECK(pr.end > pr.first);
        const int sliceN = int(pr.end - pr.first);
        const qint16 *slicePtr = raw.constData() + int(pr.first);

        ChannelConditionParams cp;
        cp.rangeVpp = 10.0;
        cp.cardRange = FRAME_CARD_RANGE_WD7104;
        cp.sampleRate = rate;

        const ScopeMeasureResult mRaw = ScopeDsp::measureChannelRaw(slicePtr, sliceN, cp, rate, ScopeDsp::kMeasureMetricAllMask);
        CHECK(mRaw.valid);
        CHECK(std::fabs(mRaw.freqHz - 1000.0) < 1.5);
        CHECK(std::fabs(mRaw.periodSec - 1e-3) < 2e-6);
        CHECK(std::fabs(mRaw.dutyPct - 50.0) < 0.6);

        cp.inverted = true;
        const ScopeMeasureResult mInv = ScopeDsp::measureChannelRaw(slicePtr, sliceN, cp, rate, ScopeDsp::kMeasureMetricAllMask);
        CHECK(mInv.valid);
        CHECK(std::fabs(mInv.freqHz - 1000.0) < 1.5);
        CHECK(std::fabs(mInv.dutyPct - 50.0) < 0.6);

        cp.inverted = false;
        const QVector<double> phys = ScopeDsp::conditionSamples(slicePtr, sliceN, cp);
        const ScopeMeasureResult mFast = ScopeDsp::measureChannel(phys, rate, fastWidthMask);
        CHECK(mFast.valid);
        CHECK(std::fabs(mFast.freqHz - 1000.0) < 1.5);
        CHECK(std::fabs(mFast.dutyPct - 50.0) < 0.6);

        const ScopeMeasureResult mFull = ScopeDsp::measureChannel(phys, rate, ScopeDsp::kMeasureMetricAllMask);
        CHECK(mFull.valid);
        CHECK(std::fabs(mFull.freqHz - 1000.0) < 1.5);
        CHECK(std::fabs(mFull.dutyPct - 50.0) < 0.6);
    }

    // 4. Asymmetric ramp (1% fast rise, 99% slow fall) at 10 MHz (1 kHz -> 10,000 pts/cycle):
    // True 50%-level duty cycle is 50.0%; old 16-sample lookback shifted the slow falling edge by ~792 pts (~+7.9% error).
    {
        const double rate = 10000000.0;
        const int periodPts = 10000;
        const int risePts = 100;
        const int fallPts = periodPts - risePts;
        const int totalPts = periodPts * 4;
        QVector<qint16> raw(totalPts);
        for (int i = 0; i < totalPts; ++i) {
            const int pos = i % periodPts;
            const double norm = (pos < risePts)
                ? (double(pos) / double(risePts))
                : (1.0 - double(pos - risePts) / double(fallPts));
            raw[i] = static_cast<qint16>(std::llround((2.0 * norm - 1.0) * 16000.0));
        }
        ChannelConditionParams cp;
        cp.rangeVpp = 10.0;
        cp.cardRange = FRAME_CARD_RANGE_WD7104;
        cp.sampleRate = rate;

        const ScopeMeasureResult mRaw = ScopeDsp::measureChannelRaw(raw.constData(), totalPts, cp, rate, ScopeDsp::kMeasureMetricAllMask);
        CHECK(mRaw.valid);
        CHECK(std::fabs(mRaw.freqHz - 1000.0) < 1.0);
        CHECK(std::fabs(mRaw.dutyPct - 50.0) < 0.5);

        cp.inverted = true;
        const ScopeMeasureResult mInv = ScopeDsp::measureChannelRaw(raw.constData(), totalPts, cp, rate, ScopeDsp::kMeasureMetricAllMask);
        CHECK(mInv.valid);
        CHECK(std::fabs(mInv.freqHz - 1000.0) < 1.0);
        CHECK(std::fabs(mInv.dutyPct - 50.0) < 0.5);

        cp.inverted = false;
        const QVector<double> phys = ScopeDsp::conditionSamples(raw.constData(), totalPts, cp);
        const ScopeMeasureResult mFast = ScopeDsp::measureChannel(phys, rate, fastWidthMask);
        CHECK(mFast.valid);
        CHECK(std::fabs(mFast.freqHz - 1000.0) < 1.0);
        CHECK(std::fabs(mFast.dutyPct - 50.0) < 0.5);

        const ScopeMeasureResult mFull = ScopeDsp::measureChannel(phys, rate, ScopeDsp::kMeasureMetricAllMask);
        CHECK(mFull.valid);
        CHECK(std::fabs(mFull.freqHz - 1000.0) < 1.0);
        CHECK(std::fabs(mFull.dutyPct - 50.0) < 0.5);
    }
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    if (app.arguments().size() != 3) {
        std::fprintf(stderr, "Usage: %s <data_dir> <out_dir>\n", argv[0]);
        return 2;
    }
    const QDir dataDir(app.arguments().at(1));
    const QDir outDir(app.arguments().at(2));
    QDir().mkpath(outDir.absolutePath());
    app.setOrganizationName(QStringLiteral("WDTests"));
    app.setApplicationName(QStringLiteral("DualBoardWD7104"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, outDir.absolutePath());

    testVoltageConverter();
    testDualBoardUiAndRouting(dataDir, outDir);
    testDualBoardSwitchPresetAndStandalone(outDir);
    testHostTelemetryPanel(outDir);
    testFixedMemDepthAndT0Anchor(outDir);
    testStorageTriggerOffsetControls(outDir);
    testLongCaptureRingPreservesTrigger(outDir);
    testHighRateFrequencyMeasurement();

    std::printf("[SUMMARY] wd7104_dual_board_test: %d checks passed, 0 failed\n", g_checks);
    return 0;
}
