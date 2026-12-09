#ifndef TDMS_WRITER_H
#define TDMS_WRITER_H

#include <QByteArray>
#include <QSaveFile>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <memory>

// 128-bit NI TDMS timestamp (little-endian on disk: fractions first, then seconds).
// seconds: signed 64-bit whole seconds since 1904-01-01 00:00:00 UTC.
// fractions: unsigned 64-bit fractional seconds in units of 2^-64 s.
struct TdmsNiTimestamp {
    quint64 fractions = 0;
    qint64 seconds = 0;

    bool operator==(const TdmsNiTimestamp &other) const
    {
        return fractions == other.fractions && seconds == other.seconds;
    }

    bool operator!=(const TdmsNiTimestamp &other) const
    {
        return !(*this == other);
    }
};

// Raw channel sample types supported by TdmsWriter (values match NI TDMS tdsDataType).
enum class TdmsSampleType : quint32 {
    Int16 = 0x02,
    Float64 = 0x0A
};

// TDMS metadata property types (values match NI TDMS tdsDataType).
enum class TdmsPropertyType : quint32 {
    Int32 = 0x03,
    Int64 = 0x04,
    UInt32 = 0x07,
    UInt64 = 0x08,
    Double = 0x0A,
    String = 0x20,
    Boolean = 0x21,
    TimeStamp = 0x44
};

struct TdmsProperty {
    QString name;
    TdmsPropertyType type = TdmsPropertyType::String;
    QString stringValue;
    qint32 int32Value = 0;
    qint64 int64Value = 0;
    quint32 uint32Value = 0;
    quint64 uint64Value = 0;
    double doubleValue = 0.0;
    bool boolValue = false;
    TdmsNiTimestamp timestampValue;

    static TdmsProperty fromString(const QString &propName, const QString &val);
    static TdmsProperty fromInt32(const QString &propName, qint32 val);
    static TdmsProperty fromInt64(const QString &propName, qint64 val);
    static TdmsProperty fromUInt32(const QString &propName, quint32 val);
    static TdmsProperty fromUInt64(const QString &propName, quint64 val);
    static TdmsProperty fromDouble(const QString &propName, double val);
    static TdmsProperty fromBool(const QString &propName, bool val);
    static TdmsProperty fromTimestamp(const QString &propName, const TdmsNiTimestamp &val);
};

struct TdmsFileMeta {
    QString title;
    QString description;
    QString author;
    QString deviceId;
    QString boardModel;
    QString timeSource;
    quint64 syncUncertaintyNs = 0;
    QString timeScale = QStringLiteral("UTC");
    qint32 taiMinusUtcS = 37;
    QVector<TdmsProperty> extraProps;
};

struct TdmsChannelDef {
    QString name;
    QString unitString = QStringLiteral("V");
    TdmsSampleType sampleType = TdmsSampleType::Int16;
    double sampleRateHz = 1000000.0;
    qint64 startUtcEpochNs = 0;
    double startOffsetSec = 0.0;
    double scaleVPerLsb = 1.0;
    double offsetV = 0.0;
    bool applyNiLinearScale = true;
    QVector<TdmsProperty> extraProps;
};

// Pure C++14 + QtCore streaming NI TDMS 2.0 (version 4713) writer.
// Produces little-endian, non-interleaved (channel-major) TDMS files compatible with
// LabVIEW, NI DIAdem, MATLAB, and Python npTDMS without any external DLLs.
class TdmsWriter {
public:
    TdmsWriter();
    ~TdmsWriter();

    TdmsWriter(const TdmsWriter &) = delete;
    TdmsWriter &operator=(const TdmsWriter &) = delete;

    bool open(const QString &filePath,
              const TdmsFileMeta &fileMeta,
              const QString &groupName,
              const QVector<TdmsChannelDef> &channels,
              QString *errOut = nullptr);

    bool writeInt16Segment(const QVector<const qint16 *> &channelPtrs,
                           quint64 pointsPerChannel,
                           QString *errOut = nullptr);

    bool writeDoubleSegment(const QVector<const double *> &channelPtrs,
                            quint64 pointsPerChannel,
                            QString *errOut = nullptr);

    bool close(QString *errOut = nullptr);
    void cancel();

    bool isOpen() const;
    quint64 totalPointsWritten() const;
    quint64 segmentCount() const;

    // Exact 128-bit integer conversions between Unix UTC epoch nanoseconds and NI 1904 timestamps.
    static TdmsNiTimestamp unixUtcNsToNiTimestamp(qint64 unixUtcEpochNs);
    static qint64 niTimestampToUnixUtcNs(const TdmsNiTimestamp &ts);
    static TdmsNiTimestamp taiNsToNiTimestamp(qint64 taiEpochNs, int taiMinusUtcS = 37);

    // TDMS object path escaping and formatting helpers.
    static QString escapePathComponent(const QString &name);
    static QString formatGroupPath(const QString &groupName);
    static QString formatChannelPath(const QString &groupName, const QString &channelName);

    // Safe loop-writing helper (treats n <= 0 as failure instead of spinning infinitely on n == 0).
    static bool writeAllToDevice(QIODevice *device, const char *data, qint64 len, QString *errOut = nullptr);

private:
    bool writeSegmentInternal(TdmsSampleType expectedType,
                              const QVector<const void *> &channelPtrs,
                              quint64 pointsPerChannel,
                              QString *errOut);
    bool writeEmptyMetadataSegment(QString *errOut);
    bool patchWfSamplesInHeader(QString *errOut);
    bool writeAllBytes(const char *data, qint64 len, QString *errOut);

    QByteArray buildFirstSegmentMeta(quint64 pointsPerChannel,
                                     bool hasRawData,
                                     QVector<qint64> *wfSamplesRelOffsets) const;
    QByteArray buildContinuationMeta(quint64 pointsPerChannel, bool matchPrevIndex) const;

    std::unique_ptr<QSaveFile> m_file;
    TdmsFileMeta m_fileMeta;
    QString m_groupName;
    QString m_groupPath;
    QVector<TdmsChannelDef> m_channels;
    QVector<QString> m_channelPaths;
    QVector<qint64> m_wfSamplesFileOffsets;

    bool m_isOpen = false;
    bool m_firstSegmentWritten = false;
    quint64 m_lastSegmentPoints = 0;
    quint64 m_totalPointsWritten = 0;
    quint64 m_segmentCount = 0;
};

#endif // TDMS_WRITER_H
