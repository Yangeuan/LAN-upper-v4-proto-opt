#ifndef TDMS_READER_H
#define TDMS_READER_H

#include "tdms_writer.h"

#include <QMap>
#include <QString>
#include <QVector>
#include <QtGlobal>

enum class TdmsReadDataType : quint32 {
    Unknown = 0x00,
    Int8    = 0x01,
    Int16   = 0x02,
    Int32   = 0x03,
    Int64   = 0x04,
    UInt8   = 0x05,
    UInt16  = 0x06,
    UInt32  = 0x07,
    UInt64  = 0x08,
    Float32 = 0x09,
    Float64 = 0x0A
};

struct TdmsChannelData {
    QString groupName;
    QString name;
    QString path;
    QString alias;
    QString unitString = QStringLiteral("V");

    int channelIndex = -1; // -1 if unspecified in properties/name
    TdmsReadDataType dataType = TdmsReadDataType::Unknown;

    double sampleRateHz = 0.0;
    qint64 startUtcEpochNs = 0;
    bool hasStartTime = false;
    double startOffsetSec = 0.0;

    bool hasLinearScale = false;
    double scaleVPerLsb = 1.0;
    double offsetV = 0.0;

    bool hasHardwareRange = false;
    double rangeVpp = 0.0;
    double probe = 1.0;
    quint8 cardRange = 0;

    quint64 totalPointsAvailable = 0;
    QVector<qint16> rawInt16;      // Populated losslessly when dataType == Int16
    QVector<double> physValues;    // Populated directly for non-Int16 numeric channels

    QMap<QString, TdmsProperty> properties;

    int loadedPointCount() const
    {
        return (dataType == TdmsReadDataType::Int16) ? rawInt16.size() : physValues.size();
    }

    bool isInt16() const { return dataType == TdmsReadDataType::Int16; }

    double sampleAtPhysical(int idx) const
    {
        if (dataType == TdmsReadDataType::Int16) {
            if (idx < 0 || idx >= rawInt16.size()) return 0.0;
            const double raw = double(rawInt16.at(idx));
            return hasLinearScale ? (raw * scaleVPerLsb + offsetV) : raw;
        }
        if (idx < 0 || idx >= physValues.size()) return 0.0;
        const double raw = physValues.at(idx);
        return hasLinearScale ? (raw * scaleVPerLsb + offsetV) : raw;
    }

    QVector<double> toPhysicalValues() const
    {
        const int n = loadedPointCount();
        QVector<double> out(n);
        if (dataType == TdmsReadDataType::Int16) {
            for (int i = 0; i < n; ++i) {
                const double raw = double(rawInt16.at(i));
                out[i] = hasLinearScale ? (raw * scaleVPerLsb + offsetV) : raw;
            }
        } else if (hasLinearScale) {
            for (int i = 0; i < n; ++i)
                out[i] = physValues.at(i) * scaleVPerLsb + offsetV;
        } else {
            out = physValues;
        }
        return out;
    }
};

struct TdmsReadResult {
    bool valid = false;
    bool truncated = false;
    QString error;

    TdmsFileMeta fileMeta;
    QMap<QString, TdmsProperty> rootProperties;
    QVector<TdmsChannelData> channels;

    // Optional standard oscilloscope trigger properties (restored when present)
    bool hasTrigger = false;
    qint64 triggerPoint = 0;
    int triggerChannel = -1;
    quint8 triggerEdge = 0;      // 0=unknown/rising, 1=falling, 2=rising
    double triggerLevelV = 0.0;
    bool triggerChannelMode = false;
    quint8 triggerEvent = 0;

    // Optional protocol error capture metadata (when written by ProtocolErrorMonitor)
    QString errorBusKind;
    QString errorType;
    QString errorSummary;

    quint64 segmentCount = 0;
    quint64 totalPointsAvailable = 0;
};

// Pure C++14 + QtCore NI TDMS 2.0 reader (zero external DLLs, Win7 SP1+ / Linux / Android).
// Supports non-interleaved & interleaved numeric channels (Int8..64, UInt8..64, Float32/64),
// multi-segment streaming files (including MatchPrev 0x00000000 & power-loss 0xFFFFFFFFFFFFFFFF EOF),
// NI Linear Scaling, 128-bit NI timestamps, and standard waveform metadata.
class TdmsReader {
public:
    // Quick header check ("TDSm" magic) without parsing the file.
    static bool isTdmsFile(const QString &filePath);

    // Unescape a TDMS object path into components, e.g. /'Group'/'CH''0' -> {"Group", "CH'0"}.
    static QStringList parseObjectPath(const QString &path);

    // Read a TDMS file. maxPointsPerChannel == 0 reads all points; otherwise caps each channel
    // at maxPointsPerChannel and sets result.truncated = true if more points exist.
    static TdmsReadResult readFile(const QString &filePath,
                                   quint64 maxPointsPerChannel = 0);
};

#endif // TDMS_READER_H
