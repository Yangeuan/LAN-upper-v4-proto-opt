#include "MainWindow.h"
#include "plotarea.h"
#include "protocol_panel.h"
#include "record_replay_dialog.h"
#include "tcp_comm_manager.h"
#include "waveformwidget.h"
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QTableView>
#include <QTcpServer>
#include <QThread>
#include <QTreeWidget>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
int checks = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::exit(1); } } while (false)

bool waitFor(const std::function<bool()> &ready)
{
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 10000) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
    }
    return ready();
}

QByteArray contents(const QString &path)
{
    QFile f(path);
    CHECK(f.open(QIODevice::ReadOnly));
    return f.readAll();
}

void storage(const QDir &data, const QDir &out)
{
    const auto records = listSmbRecords(data.filePath("v2_sim_sample"));
    CHECK(records.size() == 2);
    auto rec = openSmbReplay(records.last());
    CHECK(rec.error.isEmpty() && rec.info.startEpochNs == 1796098442135349959LL);
    CHECK(rec.timeAnchors.size() == 6 && rec.totalPoints == 23552);
    CHECK(rec.sampleIndexToTaiEpochNs(0) == 1796098442135349959LL);
    CHECK(rec.sampleIndexToTaiEpochNs(2560) == 1796098442434999232LL);
    CHECK(rec.sampleIndexToTaiEpochNs(5120) == 1796098442734648504LL);
    CHECK(rec.sampleIndexToTaiEpochNs(23552) == 1796098444575039906LL);
    const auto round = openSmbReplay(records.first(), 1);
    CHECK(listSmbTriggerRounds(round.info).size() == 3);
    CHECK(round.roundMeta.valid && round.roundMeta.triggerEpochNs == 1796098445665815131LL);
    CHECK(round.sampleIndexToTaiEpochNs(round.roundMeta.triggerPoint) == round.roundMeta.triggerEpochNs);
    CHECK(round.totalPoints == 4096 && round.segments.first().version == 2);
    auto window = readSmbReplayWindow(round, 0, 4096, 15);
    CHECK(window.spans.size() == 1);
    for (int ch = 0; ch < 4; ++ch) CHECK(window.spans.first().channels.at(ch).size() == 4096);
    CHECK(exportSmbRangeTdms(rec, out.filePath("v2_export_test.tdms"), 0, rec.totalPoints, 15).isEmpty());
    QString csv = out.filePath("v2_export_test.csv");
    CHECK(exportSmbRangeCsv(rec, csv, 0, 2, 15, true).isEmpty());
    QByteArray raw = contents(csv);
    CHECK(raw.contains("Time_ms,Time_UTC_ISO,Epoch_TAI_ns"));
    CHECK(raw.contains("0.000000,2026-12-01T04:13:25.135349959Z,1796098442135349959,"));

    ProtocolPanel protocol;
    SerialDecodeResult frames;
    SerialDecodedFrame f;
    f.startTimeMs = 0.000001;
    frames.frames.append(f);
    protocol.setDecodeResult({}, frames);
    protocol.setPacketView(false);
    protocol.setBaseEpochNs(rec.baseUtcEpochNsForT0());
    auto *model = protocol.tableView()->model();
    CHECK(model->headerData(1, Qt::Horizontal).toString() == QStringLiteral("起始时刻 (UTC)"));
    CHECK(model->index(0, 1).data().toString() == "04:13:25.135.349.960Z");
    csv = out.filePath("protocol.csv");
    CHECK(protocol.exportCsvToFile(csv));
    raw = contents(csv);
    CHECK(raw.contains("Start_UTC_ISO") && raw.contains("2026-12-01T04:13:25.135349960Z"));
}

struct TestDevice {
    QTcpServer server;
    QByteArray buffer;
    int source = FRAME_TIME_SOURCE_PTP_HW;
    int probes = 0, applies = 0;
    bool corrected = false;
    qint64 offset = 0;
    static constexpr qint64 injected = 200000000;
    TestDevice()
    {
        CHECK(server.listen(QHostAddress::LocalHost, 0));
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            auto *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                buffer += socket->readAll();
                while (buffer.size() >= int(sizeof(frame_header_t))) {
                    frame_header_t h;
                    memcpy(&h, buffer.constData(), sizeof(h));
                    CHECK(h.sof == FRAME_SOF && h.len >= sizeof(h));
                    if (buffer.size() < h.len) return;
                    QByteArray body = buffer.mid(sizeof(h), h.len - sizeof(h));
                    buffer.remove(0, h.len);
                    QByteArray response;
                    if (h.cmd == CMD_QUERY_TRIGGER_OPTIONS) response.append(char(FRAME_TRIGGER_OPTION_TIME_SYNC));
                    else if (h.cmd == CMD_SYNC_TIME) {
                        CHECK(body.size() == sizeof(time_sync_req_t));
                        time_sync_req_t req;
                        memcpy(&req, body.constData(), sizeof(req));
                        if (req.apply_offset) { ++applies; offset = req.apply_offset_ns; }
                        else ++probes;
                        time_sync_resp_t r{};
                        r.client_send_epoch_ns = req.client_send_epoch_ns;
                        r.time_source = corrected ? FRAME_TIME_SOURCE_PC_SYNC : FRAME_TIME_SOURCE_LOCAL_RTC;
                        r.server_recv_epoch_ns = TcpCommManager::currentUtcEpochNs() - injected + (corrected ? injected : 0);
                        r.server_send_epoch_ns = r.server_recv_epoch_ns;
                        r.ptp_locked = source == FRAME_TIME_SOURCE_PTP_HW;
                        response.append(reinterpret_cast<const char *>(&r), sizeof(r));
                    } else if (h.cmd == CMD_QUERY_TIME_STATUS) {
                        time_status_t s{};
                        s.time_source = source;
                        s.ptp_locked = source == FRAME_TIME_SOURCE_PTP_HW;
                        s.sync_uncertainty_ns = 50000;
                        s.ptp_offset_ns = corrected ? injected : 0;
                        s.server_epoch_ns = TcpCommManager::currentUtcEpochNs();
                        s.tai_minus_utc_s = 37;
                        response.append(reinterpret_cast<const char *>(&s), sizeof(s));
                    }
                    h.len = sizeof(h) + response.size();
                    socket->write(reinterpret_cast<const char *>(&h), sizeof(h));
                    socket->write(response);
                }
            });
        });
    }
};

void interfaceTest(const QDir &data, const QDir &out)
{
    TestDevice device;
    QSettings().setValue("network/address", "127.0.0.1");
    QSettings().setValue("network/port", device.server.serverPort());
    MainWindow w;
    w.resize(1500, 960);
    w.show();
    auto *badge = w.timeSyncStatusLabel();
    CHECK(waitFor([&] { return badge->text().contains(QStringLiteral("1588 锁定")); }));
    CHECK(device.probes == 3 && device.applies == 0);
    device.source = FRAME_TIME_SOURCE_PC_SYNC;
    w.triggerTimeSyncNow();
    CHECK(waitFor([&] { return badge->text().contains(QStringLiteral("上位机对时")); }));
    CHECK(device.probes == 6 && device.applies == 1 && qAbs(device.offset - TestDevice::injected) < 20000000);
    device.corrected = true;
    w.triggerTimeSyncNow();
    CHECK(waitFor([&] { return device.applies == 2; }));
    CHECK(device.probes == 9 && qAbs(device.offset - TestDevice::injected) < 20000000);
    device.source = FRAME_TIME_SOURCE_LOCAL_RTC;
    // The five-second status poll must observe the new source without a manual query.
    CHECK(waitFor([&] { return badge->text() == QStringLiteral("未同步(本地RTC)"); }));
    w.commManager()->disconnectFromDevice();
    auto *panel = w.recordReplayPanel();
    auto *plot = w.replayPlotArea()->activeWidget();
    CHECK(w.openStoredRecordAt(data.filePath("v2_sim_sample/1"), 0, true));
    CHECK(waitFor([&] { return plot->replayRecord() && plot->replayRecord()->info.recordId == 1; }));
    CHECK(panel->absoluteTimeButton()->isEnabled());
    CHECK(w.openStoredRecordAt(data.filePath("v2_sim_sample/2"), 1, true));
    CHECK(waitFor([&] { return plot->replayRecord() && plot->replayRecord()->round == 1; }));
    CHECK(panel->recordModel() && panel->recordModel()->totalRecordCount() >= 1);
    CHECK(panel->roundModel());
    CHECK(waitFor([&] {
        return panel->roundModel()->rowCount() == 3 &&
               !panel->roundModel()->index(0, 1).data(Qt::DisplayRole).toString().isEmpty();
    }));
    CHECK(waitFor([&] { return !plot->recordWindow().spans.isEmpty(); }));
    CHECK(!panel->recordStatusLabel()->text().contains(QStringLiteral("v2"), Qt::CaseInsensitive));
    plot->setCursorMode(WaveformWidget::CursorX);
    plot->setCursorOverlayEnabled(true);
    plot->setCursorReadoutCardVisible(true);
    plot->moveCursorX(1, 0.3);
    plot->moveCursorX(2, 0.7);
    panel->relativeTimeButton()->click();
    CHECK(!plot->isAbsoluteTimeMode());
    auto relative = w.grab();
    CHECK(!relative.isNull() && relative.save(out.filePath("v2_replay_relative.png")));
    panel->absoluteTimeButton()->click();
    CHECK(plot->isAbsoluteTimeMode());
    auto absolute = w.grab();
    CHECK(!absolute.isNull() && absolute.save(out.filePath("v2_replay_absolute.png")));
    CHECK(relative.toImage() != absolute.toImage());
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    if (app.arguments().size() != 3) return 2;
    const QDir data(app.arguments().at(1)), out(app.arguments().at(2));
    app.setOrganizationName("WDTests");
    app.setApplicationName("ReplayV2");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, out.absolutePath());
    setDisplayTimeZoneSettingMinutes(0);
    storage(data, out);
    interfaceTest(data, out);
    std::printf("%d checks passed\n", checks);
    return 0;
}
