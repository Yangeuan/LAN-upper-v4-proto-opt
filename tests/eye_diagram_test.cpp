#include "eye_diagram_engine.h"
#include "local_v2_recorder.h"
#include "smb_record_reader.h"
#include "http_range_record_client.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

static int passed=0, failed=0;
static void check(bool ok,const char *name){std::printf("%s %s\n",ok?"PASS":"FAIL",name);ok?++passed:++failed;std::fflush(stdout);}

namespace {

class RangeServerThread final : public QThread {
public:
    RangeServerThread(const QString &fixtureRoot, quint64 recordId)
        : m_fixtureRoot(fixtureRoot), m_recordId(recordId) {}

    bool waitReady(quint16 &portOut) {
        m_ready.acquire();
        portOut = m_port;
        return m_ok;
    }

protected:
    void run() override {
        QTcpServer server;
        m_ok = server.listen(QHostAddress::LocalHost, 0);
        m_port = m_ok ? server.serverPort() : 0;
        const QString fixtureRoot = m_fixtureRoot;
        const quint64 recordId = m_recordId;

        QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, fixtureRoot, recordId]() {
            while (server.hasPendingConnections()) {
                QTcpSocket *socket = server.nextPendingConnection();
                auto *buffer = new QByteArray;
                QObject::connect(socket, &QTcpSocket::disconnected, socket, [socket, buffer]() {
                    delete buffer;
                    socket->deleteLater();
                });
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, buffer, fixtureRoot, recordId]() {
                    *buffer += socket->readAll();
                    const int end = buffer->indexOf("\r\n\r\n");
                    if (end < 0) return;
                    const QByteArray header = buffer->left(end);
                    buffer->remove(0, end + 4);

                    const auto lines = header.split('\n');
                    const auto reqParts = lines.first().trimmed().split(' ');
                    const QByteArray method = reqParts.value(0);
                    const QByteArray rawTarget = reqParts.value(1);
                    const QByteArray decodedPath = QByteArray::fromPercentEncoding(rawTarget);
                    const QString targetStr = QString::fromUtf8(decodedPath);

                    if (targetStr.startsWith(QLatin1String("/api/ls"))) {
                        QJsonObject entry;
                        entry.insert(QStringLiteral("name"), QString::number(recordId));
                        entry.insert(QStringLiteral("isDir"), true);
                        QJsonArray entries;
                        entries.append(entry);
                        QJsonObject rootObject;
                        rootObject.insert(QStringLiteral("entries"), entries);
                        const QByteArray body = QJsonDocument(rootObject).toJson(QJsonDocument::Compact);
                        socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) +
                                      "\r\nConnection: close\r\n\r\n" + body);
                        socket->disconnectFromHost();
                        return;
                    }

                    const QString recPrefix = QStringLiteral("/files/%1").arg(recordId);
                    QString relative;
                    if (targetStr == recPrefix || targetStr == recPrefix + QLatin1Char('/')) {
                        relative = QStringLiteral("record.json");
                    } else if (targetStr.startsWith(recPrefix + QLatin1Char('/'))) {
                        relative = targetStr.mid(recPrefix.size() + 1);
                    } else {
                        const QByteArray body = "no";
                        socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\nConnection: close\r\n\r\n" + body);
                        socket->disconnectFromHost();
                        return;
                    }

                    const QString root = QDir(fixtureRoot).filePath(QString::number(recordId));
                    QFile file(QDir(root).filePath(relative));
                    if (!file.open(QIODevice::ReadOnly)) {
                        const QByteArray body = "no";
                        socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\nConnection: close\r\n\r\n" + body);
                        socket->disconnectFromHost();
                        return;
                    }

                    const qint64 size = file.size();
                    if (method == "HEAD") {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(size) +
                                      "\r\nConnection: close\r\n\r\n");
                        socket->disconnectFromHost();
                        return;
                    }

                    qint64 first = 0, last = size - 1;
                    int status = 200;
                    const QByteArray lower = header.toLower();
                    const int rangeAt = lower.indexOf("range: bytes=");
                    if (rangeAt >= 0) {
                        const auto pair = lower.mid(rangeAt + 13).split('\r').first().split('-');
                        first = pair.first().toLongLong();
                        last = qMin(last, pair.value(1).toLongLong());
                        status = 206;
                    }
                    file.seek(first);
                    const QByteArray body = file.read(last - first + 1);
                    QByteArray response = "HTTP/1.1 " + QByteArray::number(status) +
                                          (status == 206 ? " Partial Content\r\n" : " OK\r\n");
                    response += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
                    if (status == 206) {
                        response += "Content-Range: bytes " + QByteArray::number(first) + "-" +
                                    QByteArray::number(last) + "/" + QByteArray::number(size) + "\r\n";
                    }
                    response += "Connection: close\r\n\r\n" + body;
                    socket->write(response);
                    socket->disconnectFromHost();
                });
            }
        });

        m_ready.release();
        if (m_ok) exec();
    }

private:
    QString m_fixtureRoot;
    quint64 m_recordId = 0;
    QSemaphore m_ready;
    quint16 m_port = 0;
    bool m_ok = false;
};

bool generateTempFixture(const QString &rootDir)
{
    LocalRecordOpenConfig cfg;
    cfg.rootDir = rootDir;
    cfg.boardModel = QStringLiteral("WD7104");
    cfg.acqMode = 1; // continuous
    cfg.triggerRun = false;
    cfg.sampleRateHz = 1000000u;
    cfg.channelMask = 0x1u;
    cfg.cardRange = FRAME_CARD_RANGE_WD7104;
    LocalRecordChannelMeta ch0;
    ch0.ch = 0;
    ch0.name = QStringLiteral("CH0");
    ch0.rangeCode = 1;
    ch0.rangeV = 10.0;
    ch0.scaleVPerLsb = 10.0 / 32768.0;
    ch0.offsetV = 0.0;
    cfg.channels.push_back(ch0);

    LocalV2Recorder rec;
    QString err;
    if (!rec.open(cfg, &err)) return false;
    constexpr uint32_t kPts = 4096u;
    std::vector<int16_t> samples(kPts);
    for (uint32_t i = 0; i < kPts; ++i)
        samples[i] = int16_t(10000.0 * std::sin(2.0 * 3.14159265358979 * double(i) / 32.0));
    const bool pushed = rec.pushBlock(std::move(samples), kPts, 1700000000000000000LL, 1000000LL);
    const bool finished = rec.finish(0);
    return pushed && finished;
}

} // namespace

int main(int argc,char **argv)
{
    QCoreApplication app(argc,argv);
    constexpr double fs=100e6, rate=10e6;
    constexpr int n=200000;
    QVector<double> wave(n),clean(n),clock(n),noisy(n),slewing(n);
    quint32 state=0x7fffffff;
    const auto nextBit=[&state](){const quint32 b=((state>>30)^(state>>27))&1u;state=((state<<1)|b)&0x7fffffff;return state>>30;};
    bool bit=false;double filtered=-.45;
    for(int i=0;i<n;++i){
        if(i%10==0)bit=nextBit();
        clean[i]=bit?.5:-.5;
        clock[i]=(i%10<5)?1:0;
        filtered=.86*filtered+.14*clean[i];
        slewing[i]=filtered;
        wave[i]=clean[i];
        noisy[i]=clean[i]+.23*std::sin(i*1.731)+.18*std::sin(i*.193)+.23*std::sin((i/10)*1.327);
    }
    EyeDiagramConfig cfg;cfg.nominalBitRateHz=rate;cfg.histWidth=260;cfg.histHeight=160;cfg.maskEnabled=true;cfg.maskHalfWidthUi=.17;cfg.maskHalfHeightV=.08;cfg.pllBandwidthRatio=.02;
    const auto eye=EyeDiagramEngine::analyze(wave,fs,cfg);
    check(eye.error.isEmpty(),"clean PLL locks");
    check(eye.recoveredBitRateHz>9e6&&eye.recoveredBitRateHz<11e6,"recovers bit rate");
    check(eye.eyeHeightV>.8,"eye height exceeds 80 percent Vpp");
    check(eye.eyeWidthUi>.7,"eye width exceeds 0.7 UI");
    check(eye.maskPass,"clean hex mask passes");

    // Band-limited slewing NRZ waveform proves 0.4-UI phase alignment is fixed across histogram, jitter and mask.
    const auto slewEye=EyeDiagramEngine::analyze(slewing,fs,cfg);
    check(slewEye.error.isEmpty(),"slewing NRZ PLL locks");
    check(slewEye.maskPass,"slewing NRZ clean hex mask passes");
    check(slewEye.eyeHeightV > cfg.maskHalfHeightV, "slewing NRZ eye height exceeds mask half-height");

    // Auto bit-rate estimation: 10 Mbps @ 100 MSa/s
    EyeDiagramConfig autoCfg;
    autoCfg.autoBitRate = true;
    autoCfg.histWidth = 200;
    autoCfg.histHeight = 120;
    const auto auto10m = EyeDiagramEngine::analyze(slewing, fs, autoCfg);
    check(auto10m.error.isEmpty() && auto10m.recoveredBitRateHz > 9.5e6 && auto10m.recoveredBitRateHz < 10.5e6,
          "autoBitRate recovers 10 Mbps at 100 MSa/s");

    // Auto bit-rate estimation: 115.2 kbps PRBS/UART @ 1 MSa/s
    constexpr double fsUart = 1e6;
    constexpr double uartBaud = 115200.0;
    constexpr int nUart = 20000;
    QVector<double> uart(nUart);
    quint32 uLfsr = 0x7fffffff;
    int lastSym = -1;
    double target = 3.3;
    double uartFilt = 3.3;
    for (int i = 0; i < nUart; ++i) {
        const int sym = int(std::floor(double(i) * uartBaud / fsUart));
        if (sym != lastSym) {
            lastSym = sym;
            const quint32 b = ((uLfsr >> 30) ^ (uLfsr >> 27)) & 1u;
            uLfsr = ((uLfsr << 1) | b) & 0x7fffffff;
            target = (uLfsr >> 30) ? 3.3 : 0.0;
        }
        uartFilt = 0.60 * uartFilt + 0.40 * target;
        uart[i] = uartFilt;
    }
    const auto autoUart = EyeDiagramEngine::analyze(uart, fsUart, autoCfg);
    if (!(autoUart.error.isEmpty() && autoUart.recoveredBitRateHz > 110e3 && autoUart.recoveredBitRateHz < 121e3))
        std::printf("  [info] autoUart: rate=%.1f traces=%d err=%s\n",
                    autoUart.recoveredBitRateHz, autoUart.totalTraces, qPrintable(autoUart.error));
    check(autoUart.error.isEmpty() && autoUart.recoveredBitRateHz > 110e3 && autoUart.recoveredBitRateHz < 121e3,
          "autoBitRate recovers 115.2 kbps at 1 MSa/s");

    const auto degraded=EyeDiagramEngine::analyze(noisy,fs,cfg);
    check(degraded.error.isEmpty()&&degraded.eyeHeightV<eye.eyeHeightV,"noise reduces eye opening");
    check(!degraded.maskPass&&degraded.maskViolations,"noise causes hex mask violations");
    QVector<double> pos=wave;for(int i=0;i<n;++i)pos[i]+=-.1;
    const QVector<double> neg(n, -.1);
    cfg.differential=true;
    const auto differential=EyeDiagramEngine::analyze(pos,fs,cfg,&neg);
    check(differential.error.isEmpty()&&differential.eyeHeightV>.8,"differential input");
    cfg.differential=false;cfg.clockMode=EyeDiagramConfig::ExternalClock;cfg.extClockThresholdV=.5;
    const auto external=EyeDiagramEngine::analyze(clean,fs,cfg,nullptr,&clock);
    check(external.error.isEmpty()&&external.totalTraces>1000,"external clock");
    cfg.clockMode=EyeDiagramConfig::SoftwarePllCdr;

    QTemporaryDir tempDir;
    QString fixtureRoot;
    if (app.arguments().size() >= 2 && QDir(app.arguments().at(1)).exists()) {
        fixtureRoot = app.arguments().at(1);
    } else {
        check(tempDir.isValid() && generateTempFixture(tempDir.path()), "generate standalone WD22 v2 fixture");
        fixtureRoot = tempDir.path();
    }
    const auto local=listSmbRecords(fixtureRoot);
    check(local.size()>0,"list local WD22 fixture");
    if(local.isEmpty()) return 2;
    const auto it=std::find_if(local.cbegin(),local.cend(),[](const SmbRecordInfo &item){return !item.triggerRun;});
    check(it!=local.cend(),"select continuous record fixture");
    if(it==local.cend()) return 2;
    const auto info=*it;
    const auto localRec=openSmbReplay(info);
    const auto localWin=readSmbReplayWindow(localRec,0,qMin<quint64>(1024,localRec.totalPoints),info.channelMask,0);
    check(localRec.complete&&!localWin.spans.isEmpty(),"read local WD22 fixture");
    const auto expected=localWin.spans.first().channels.first();
    const auto recordId=info.recordId;
    QString error;

    RangeServerThread serverThread(fixtureRoot, recordId);
    serverThread.start();
    quint16 serverPort = 0;
    const bool listening = serverThread.waitReady(serverPort);
    check(listening, "listen local HTTP range server on serverThread");
    if (listening) {
        const QString url=QStringLiteral("http://127.0.0.1:%1").arg(serverPort);
        const auto ids=HttpRangeRecordClient(url).listRecords(&error);
        check(ids==QStringList{QString::number(recordId)},"HTTP api ls lists WD22 record");
        const auto remote=listSmbRecords(url,&error);
        check(remote.size()==1&&remote.first().recordId==recordId,"HTTP lists parsed WD22 metadata");
        if(remote.size()==1){
            const auto replay=openSmbReplay(remote.first());
            const auto window=readSmbReplayWindow(replay,0,qMin<quint64>(1024,replay.totalPoints),remote.first().channelMask,0);
            const auto actual=window.spans.isEmpty()?QVector<qint16>{}:window.spans.first().channels.first();
            check(replay.complete&&actual==expected,"HTTP replay samples match local WD22 samples");
        }
    }
    serverThread.quit();
    serverThread.wait();
    std::printf("eye_diagram_test %d passed, %d failed\n",passed,failed);
    return failed?1:0;
}
