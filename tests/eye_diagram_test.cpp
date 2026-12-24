#include "eye_diagram_engine.h"
#include "local_v2_recorder.h"
#include "smb_record_reader.h"
#include "http_range_record_client.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstdio>

static int passed=0, failed=0;
static void check(bool ok,const char *name){std::printf("%s %s\n",ok?"PASS":"FAIL",name);ok?++passed:++failed;std::fflush(stdout);}

int main(int argc,char **argv)
{
    QCoreApplication app(argc,argv);
    constexpr double fs=100e6, rate=10e6;
    constexpr int n=200000;
    QVector<double> wave(n),clean(n),clock(n),noisy(n),diffB(n);
    quint32 state=0x7fffffff;
    const auto nextBit=[&state](){const quint32 b=((state>>30)^(state>>27))&1u;state=((state<<1)|b)&0x7fffffff;return state>>30;};
    bool bit=false;double filtered=-.45;
    for(int i=0;i<n;++i){if(i%10==0)bit=nextBit();clean[i]=bit?.5:-.5;clock[i]=(i%10<5)?1:0;filtered=.86*filtered+.14*clean[i];wave[i]=clean[i];noisy[i]=clean[i]+.23*std::sin(i*1.731)+.18*std::sin(i*.193)+.23*std::sin((i/10)*1.327);diffB[i]=-.1;}
    EyeDiagramConfig cfg;cfg.nominalBitRateHz=rate;cfg.histWidth=260;cfg.histHeight=160;cfg.maskEnabled=true;cfg.maskHalfWidthUi=.17;cfg.maskHalfHeightV=.08;cfg.pllBandwidthRatio=.02;
    const auto eye=EyeDiagramEngine::analyze(wave,fs,cfg);
    check(eye.error.isEmpty(),"clean PLL locks");
    check(eye.recoveredBitRateHz>9e6&&eye.recoveredBitRateHz<11e6,"recovers bit rate");
    check(eye.eyeHeightV>.8,"eye height exceeds 80 percent Vpp");
    check(eye.eyeWidthUi>.7,"eye width exceeds 0.7 UI");
    check(eye.maskPass,"clean hex mask passes");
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

    if (app.arguments().size()<2) { std::fprintf(stderr,"fixture argument missing\n"); return 2; }
    const QString fixtureRoot=app.arguments().at(1);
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

    QTcpServer server;
    check(server.listen(QHostAddress::LocalHost,0),"listen local HTTP range server");
    QByteArray request;
    QThread serverThread;
    QObject::connect(&server,&QTcpServer::newConnection,&server,[&,recordId](){
        auto *socket=server.nextPendingConnection();
        QObject::connect(socket,&QTcpSocket::readyRead,socket,[socket,&request,fixtureRoot,recordId](){request+=socket->readAll();if(!request.contains("\r\n\r\n"))return;
            const int end=request.indexOf("\r\n\r\n");const QByteArray header=request.left(end);request.clear();const auto lines=header.split('\n');
            QString relative;bool directory=false;for(auto line:lines){const auto q=line.indexOf("GET ");if(q>=0){const auto path=QByteArray::fromPercentEncoding(line.mid(q+4).split(' ').first());const auto name=QString::fromUtf8(path).section('/',-1);directory=name==QString::number(recordId);relative=directory?"":name;}}
            const auto lower=header.toLower();const int rangeAt=lower.indexOf("range: bytes=");
            const auto root=QDir(fixtureRoot).filePath(QString::number(recordId));
            if(header.startsWith("GET /api/ls")){QJsonObject entry;entry.insert("name",QString::number(recordId));entry.insert("isDir",true);QJsonArray entries;entries.append(entry);QJsonObject rootObject;rootObject.insert("entries",entries);const auto body=QJsonDocument(rootObject).toJson(QJsonDocument::Compact);socket->write("HTTP/1.1 200 OK\r\nContent-Length: "+QByteArray::number(body.size())+"\r\nConnection: close\r\n\r\n"+body);socket->disconnectFromHost();return;}
            if(directory){relative="record.json";}
            const auto path=QDir(root).filePath(relative);QFile file(path);
            if(!file.open(QIODevice::ReadOnly)){const QByteArray body="no";socket->write("HTTP/1.1 404 Missing\r\nContent-Length: 2\r\nConnection: close\r\n\r\n"+body);socket->disconnectFromHost();return;}
            const qint64 size=file.size();qint64 first=0,last=size-1;int status=200;
            if(rangeAt>=0){const auto range=lower.mid(rangeAt+13).split('\r').first().split('=');const auto pair=range.last().split('-');first=pair.first().toLongLong();last=qMin(last,pair.value(1).toLongLong());status=206;}
            file.seek(first);const QByteArray body=file.read(last-first+1);
            QByteArray response="HTTP/1.1 "+QByteArray::number(status)+(status==206?" Partial Content\r\n":" OK\r\n");
            response+="Content-Length: "+QByteArray::number(body.size())+"\r\n";
            if(status==206)response+="Content-Range: bytes "+QByteArray::number(first)+"-"+QByteArray::number(last)+"/"+QByteArray::number(size)+"\r\n";
            response+="Connection: close\r\n\r\n"+body;socket->write(response);socket->disconnectFromHost();
        });
    });
    server.moveToThread(&serverThread);serverThread.start();
    const QString url=QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    const auto ids=HttpRangeRecordClient(url).listRecords(&error);
    check(ids==QStringList{QString::number(recordId)},"HTTP api ls lists WD22 record");
    const auto remote=listSmbRecords(url,&error);
    check(remote.size()==1&&remote.first().recordId==recordId,"HTTP lists parsed WD22 metadata");
    if(remote.size()==1){const auto replay=openSmbReplay(remote.first());const auto window=readSmbReplayWindow(replay,0,qMin<quint64>(1024,replay.totalPoints),remote.first().channelMask,0);
        const auto actual=window.spans.isEmpty()?QVector<qint16>{}:window.spans.first().channels.first();
        check(replay.complete&&actual==expected,"HTTP replay samples match local WD22 samples");
    }
    serverThread.quit();serverThread.wait();
    std::printf("eye_diagram_test %d passed, %d failed\n",passed,failed);
    return failed?1:0;
}
