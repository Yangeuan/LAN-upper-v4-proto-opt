#ifndef DATAPARSER_H
#define DATAPARSER_H

#include "protocol.h"
#include <QByteArray>
#include <QString>

struct WaveFileTrigger {
    qint32 point;
    bool channelTrigger;
    qint32 levelUv;
    int source;
    quint8 edge;
    quint8 event = 0;
};

QString triggerEventText(quint8 event);

class DataParser
{
public:
    // 解析 SMB 2048 字节文件头，校验 magic 与 headerSize。
    static bool parseSmbHeader(const QByteArray &header, WdFileHdr &out, QString *err = nullptr);
    static void writeWaveFileTrigger(WdFileHdr &header, const WaveFileTrigger &trigger);
    static bool readWaveFileTrigger(const WdFileHdr &header, WaveFileTrigger &trigger);
};

#endif // DATAPARSER_H
