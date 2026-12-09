#include "dataparser.h"
#include "frame_def.h"
#include <QtAlgorithms>
#include <QtEndian>
#include <cstring>

namespace {
constexpr char kTriggerTag[] = "TRG1";
}

QString triggerEventText(quint8 event)
{
    switch (event) {
    case FRAME_TRIGGER_EVENT_ARMED: return QStringLiteral("等待触发");
    case FRAME_TRIGGER_EVENT_EDGE: return QStringLiteral("已触发");
    case FRAME_TRIGGER_EVENT_AUTO: return QStringLiteral("自动补采");
    case FRAME_TRIGGER_EVENT_FORCED: return QStringLiteral("强制触发");
    case FRAME_TRIGGER_EVENT_SOFTWARE: return QStringLiteral("软件触发");
    default: return {};
    }
}

bool DataParser::parseSmbHeader(const QByteArray &header, WdFileHdr &out, QString *err)
{
    if (header.size() < WD_FILE_HDR_SIZE) {
        if (err) *err = QStringLiteral("波形文件头长度不足 2048 字节");
        return false;
    }
    std::memcpy(&out, header.constData(), sizeof(WdFileHdr));
    if (out.magic != WD_MAGIC_FILE || out.version != WD_FILE_VERSION) {
        if (err) *err = QStringLiteral("波形文件标识或版本不支持");
        return false;
    }
    if (out.headerSize != WD_FILE_HDR_SIZE || !out.chMask || !out.sampCount ||
        out.sampCount > WD_LIVE_RAW_MAX_POINTS ||
        quint64(out.sampCount) * qPopulationCount(out.chMask) * sizeof(qint16) > WD_LIVE_RAW_BUDGET_BYTES) {
        if (err) *err = QStringLiteral("波形文件的头长度、通道或点数错误");
        return false;
    }
    return true;
}

void DataParser::writeWaveFileTrigger(WdFileHdr &header, const WaveFileTrigger &trigger)
{
    // rsvd[0] stores the board range. Version 2 readers can ignore the tagged extension.
    std::memcpy(header.rsvd + 1, kTriggerTag, 4);
    header.rsvd[5] = trigger.channelTrigger ? 1 : 0;
    qToLittleEndian(trigger.point, header.rsvd + 6);
    qToLittleEndian(trigger.levelUv, header.rsvd + 10);
    header.rsvd[14] = trigger.source >= 0 ? quint8(trigger.source + 1) : 0;
    header.rsvd[15] = trigger.edge;
    header.rsvd[16] = trigger.event;
}

bool DataParser::readWaveFileTrigger(const WdFileHdr &header, WaveFileTrigger &trigger)
{
    if (std::memcmp(header.rsvd + 1, kTriggerTag, 4) != 0 || header.rsvd[5] > 1) return false;
    const qint32 point = qFromLittleEndian<qint32>(header.rsvd + 6);
    const int source = header.rsvd[14];
    const quint8 edge = header.rsvd[15];
    const quint8 event = header.rsvd[16];
    trigger = {point, header.rsvd[5] != 0, qFromLittleEndian<qint32>(header.rsvd + 10),
               source >= 1 && source <= int(WD6522_CHANNEL_COUNT) ? source - 1 : -1,
               (edge == 1 || edge == 2 || edge == 4 || edge == 8) ? edge : quint8(0),
               event <= FRAME_TRIGGER_EVENT_SOFTWARE ? event : quint8(0)};
    return true;
}
