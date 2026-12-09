#include "tdms_writer.h"

#include <QSet>
#include <QtEndian>

#include <cmath>
#include <cstring>
#include <limits>

namespace {

constexpr quint32 kTdmsVersion = 4713u; // NI TDMS 2.0 (0x00001269)
constexpr qint64 kLeadInSize = 28;

constexpr quint32 kTocMetaData = 1u << 1;
constexpr quint32 kTocNewObjList = 1u << 2;
constexpr quint32 kTocRawData = 1u << 3;

constexpr quint32 kRawDataIndexNone = 0xFFFFFFFFu;
constexpr quint32 kRawDataIndexMatchPrev = 0x00000000u;
constexpr quint32 kRawDataIndexFixedLen = 20u; // 4(len) + 4(type) + 4(dim) + 8(count)
constexpr quint32 kArrayDimension1D = 1u;

constexpr qint64 kNsPerSec = 1000000000LL;
constexpr quint64 kNsPerSecU64 = 1000000000ULL;
constexpr qint64 kUnixToNiEpochOffsetS = 2082844800LL; // 1904-01-01 to 1970-01-01 UTC

void setError(QString *errOut, const QString &msg)
{
    if (errOut) {
        *errOut = msg;
    }
}

void appendU8(QByteArray &buf, quint8 v)
{
    buf.append(static_cast<char>(v));
}

void appendU32LE(QByteArray &buf, quint32 v)
{
    const quint32 le = qToLittleEndian(v);
    buf.append(reinterpret_cast<const char *>(&le), sizeof(le));
}

void appendI32LE(QByteArray &buf, qint32 v)
{
    const qint32 le = qToLittleEndian(v);
    buf.append(reinterpret_cast<const char *>(&le), sizeof(le));
}

void appendU64LE(QByteArray &buf, quint64 v)
{
    const quint64 le = qToLittleEndian(v);
    buf.append(reinterpret_cast<const char *>(&le), sizeof(le));
}

void appendI64LE(QByteArray &buf, qint64 v)
{
    const qint64 le = qToLittleEndian(v);
    buf.append(reinterpret_cast<const char *>(&le), sizeof(le));
}

void appendDoubleLE(QByteArray &buf, double v)
{
    quint64 bits = 0;
    static_assert(sizeof(bits) == sizeof(v), "double must be 64-bit IEEE 754");
    std::memcpy(&bits, &v, sizeof(bits));
    appendU64LE(buf, bits);
}

void appendTdmsString(QByteArray &buf, const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    appendU32LE(buf, static_cast<quint32>(utf8.size()));
    buf.append(utf8);
}

void appendProperty(QByteArray &buf, const TdmsProperty &prop)
{
    appendTdmsString(buf, prop.name);
    appendU32LE(buf, static_cast<quint32>(prop.type));

    switch (prop.type) {
    case TdmsPropertyType::Int32:
        appendI32LE(buf, prop.int32Value);
        break;
    case TdmsPropertyType::Int64:
        appendI64LE(buf, prop.int64Value);
        break;
    case TdmsPropertyType::UInt32:
        appendU32LE(buf, prop.uint32Value);
        break;
    case TdmsPropertyType::UInt64:
        appendU64LE(buf, prop.uint64Value);
        break;
    case TdmsPropertyType::Double:
        appendDoubleLE(buf, prop.doubleValue);
        break;
    case TdmsPropertyType::String:
        appendTdmsString(buf, prop.stringValue);
        break;
    case TdmsPropertyType::Boolean:
        appendU8(buf, prop.boolValue ? 1u : 0u);
        break;
    case TdmsPropertyType::TimeStamp:
        appendU64LE(buf, prop.timestampValue.fractions);
        appendI64LE(buf, prop.timestampValue.seconds);
        break;
    }
}

QByteArray buildLeadIn(quint32 tocMask, quint64 nextSegmentOffset, quint64 rawDataOffset)
{
    QByteArray leadIn;
    leadIn.reserve(static_cast<int>(kLeadInSize));
    leadIn.append("TDSm", 4);
    appendU32LE(leadIn, tocMask);
    appendU32LE(leadIn, kTdmsVersion);
    appendU64LE(leadIn, nextSegmentOffset);
    appendU64LE(leadIn, rawDataOffset);
    return leadIn;
}

quint64 sampleByteSize(TdmsSampleType type)
{
    switch (type) {
    case TdmsSampleType::Int16:
        return sizeof(qint16);
    case TdmsSampleType::Float64:
        return sizeof(double);
    }
    return 0;
}

} // namespace

// --- TdmsProperty factories ---

TdmsProperty TdmsProperty::fromString(const QString &propName, const QString &val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::String;
    p.stringValue = val;
    return p;
}

TdmsProperty TdmsProperty::fromInt32(const QString &propName, qint32 val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::Int32;
    p.int32Value = val;
    return p;
}

TdmsProperty TdmsProperty::fromInt64(const QString &propName, qint64 val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::Int64;
    p.int64Value = val;
    return p;
}

TdmsProperty TdmsProperty::fromUInt32(const QString &propName, quint32 val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::UInt32;
    p.uint32Value = val;
    return p;
}

TdmsProperty TdmsProperty::fromUInt64(const QString &propName, quint64 val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::UInt64;
    p.uint64Value = val;
    return p;
}

TdmsProperty TdmsProperty::fromDouble(const QString &propName, double val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::Double;
    p.doubleValue = val;
    return p;
}

TdmsProperty TdmsProperty::fromBool(const QString &propName, bool val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::Boolean;
    p.boolValue = val;
    return p;
}

TdmsProperty TdmsProperty::fromTimestamp(const QString &propName, const TdmsNiTimestamp &val)
{
    TdmsProperty p;
    p.name = propName;
    p.type = TdmsPropertyType::TimeStamp;
    p.timestampValue = val;
    return p;
}

// --- TdmsWriter ---

TdmsWriter::TdmsWriter() = default;

TdmsWriter::~TdmsWriter()
{
    cancel();
}

TdmsNiTimestamp TdmsWriter::unixUtcNsToNiTimestamp(qint64 unixUtcEpochNs)
{
    // Exact floor division into whole seconds and non-negative remainder in [0, 999999999].
    qint64 unixSec = unixUtcEpochNs / kNsPerSec;
    qint64 remNs = unixUtcEpochNs % kNsPerSec;
    if (remNs < 0) {
        remNs += kNsPerSec;
        unixSec -= 1;
    }

    // Compute round((remNs * 2^64) / 10^9) using exact 128-bit integer arithmetic
    // decomposed into two overflow-free 64-bit division steps (portable across GCC/MSVC).
    // Numerator = (remNs << 64) + (10^9 / 2).
    // Since remNs < 10^9 < 2^30, (remNs << 32) < 2^62 fits cleanly in quint64.
    const quint64 remU = static_cast<quint64>(remNs);
    const quint64 halfNs = kNsPerSecU64 / 2ULL;

    const quint64 t1 = remU << 32;
    const quint64 q1 = t1 / kNsPerSecU64;
    const quint64 r1 = t1 % kNsPerSecU64;

    const quint64 t2 = (r1 << 32) | halfNs;
    const quint64 q2 = t2 / kNsPerSecU64;

    TdmsNiTimestamp ts;
    ts.fractions = (q1 << 32) | q2;
    ts.seconds = unixSec + kUnixToNiEpochOffsetS;
    return ts;
}

qint64 TdmsWriter::niTimestampToUnixUtcNs(const TdmsNiTimestamp &ts)
{
    // Compute round((fractions * 10^9) / 2^64) using exact 64-bit split multiplication.
    // fractions = (hi << 32) + lo.
    // fractions * 10^9 = (hi * 10^9) << 32 + (lo * 10^9).
    // Bit 63 of the 128-bit product corresponds to bit 31 of mid = pHi + (pLo >> 32).
    const quint64 hi = ts.fractions >> 32;
    const quint64 lo = ts.fractions & 0xFFFFFFFFULL;

    const quint64 pLo = lo * kNsPerSecU64;
    const quint64 pHi = hi * kNsPerSecU64;
    const quint64 mid = pHi + (pLo >> 32);

    quint64 ns = (mid + (1ULL << 31)) >> 32;
    qint64 unixSec = ts.seconds - kUnixToNiEpochOffsetS;
    if (ns >= kNsPerSecU64) {
        ns -= kNsPerSecU64;
        unixSec += 1;
    }

    return unixSec * kNsPerSec + static_cast<qint64>(ns);
}

TdmsNiTimestamp TdmsWriter::taiNsToNiTimestamp(qint64 taiEpochNs, int taiMinusUtcS)
{
    const qint64 utcEpochNs = taiEpochNs - static_cast<qint64>(taiMinusUtcS) * kNsPerSec;
    return unixUtcNsToNiTimestamp(utcEpochNs);
}

QString TdmsWriter::escapePathComponent(const QString &name)
{
    QString escaped = name;
    escaped.replace(QLatin1Char('\''), QStringLiteral("''"));
    return escaped;
}

QString TdmsWriter::formatGroupPath(const QString &groupName)
{
    return QStringLiteral("/'%1'").arg(escapePathComponent(groupName));
}

QString TdmsWriter::formatChannelPath(const QString &groupName, const QString &channelName)
{
    return QStringLiteral("/'%1'/'%2'")
        .arg(escapePathComponent(groupName), escapePathComponent(channelName));
}

bool TdmsWriter::open(const QString &filePath,
                      const TdmsFileMeta &fileMeta,
                      const QString &groupName,
                      const QVector<TdmsChannelDef> &channels,
                      QString *errOut)
{
    if (m_isOpen) {
        setError(errOut, QStringLiteral("TdmsWriter is already open."));
        return false;
    }
    if (filePath.isEmpty()) {
        setError(errOut, QStringLiteral("TDMS output file path is empty."));
        return false;
    }
    if (groupName.isEmpty()) {
        setError(errOut, QStringLiteral("TDMS group name is empty."));
        return false;
    }
    if (channels.isEmpty()) {
        setError(errOut, QStringLiteral("TDMS channel list is empty."));
        return false;
    }

    QSet<QString> seenNames;
    for (int i = 0; i < channels.size(); ++i) {
        const TdmsChannelDef &ch = channels.at(i);
        if (ch.name.isEmpty()) {
            setError(errOut, QStringLiteral("TDMS channel %1 has an empty name.").arg(i));
            return false;
        }
        if (seenNames.contains(ch.name)) {
            setError(errOut, QStringLiteral("Duplicate TDMS channel name: '%1'.").arg(ch.name));
            return false;
        }
        seenNames.insert(ch.name);

        if (!std::isfinite(ch.sampleRateHz) || ch.sampleRateHz <= 0.0) {
            setError(errOut, QStringLiteral("TDMS channel '%1' has invalid sample rate.").arg(ch.name));
            return false;
        }
        if (sampleByteSize(ch.sampleType) == 0) {
            setError(errOut, QStringLiteral("TDMS channel '%1' has unsupported sample type.").arg(ch.name));
            return false;
        }
    }

    std::unique_ptr<QSaveFile> file(new QSaveFile(filePath));
    if (!file->open(QIODevice::WriteOnly)) {
        setError(errOut,
                 QStringLiteral("Failed to open TDMS file '%1': %2")
                     .arg(filePath, file->errorString()));
        return false;
    }

    m_file = std::move(file);
    m_fileMeta = fileMeta;
    m_groupName = groupName;
    m_groupPath = formatGroupPath(groupName);
    m_channels = channels;
    m_channelPaths.clear();
    m_channelPaths.reserve(channels.size());
    for (const TdmsChannelDef &ch : channels) {
        m_channelPaths.append(formatChannelPath(groupName, ch.name));
    }
    m_wfSamplesFileOffsets.clear();

    m_isOpen = true;
    m_firstSegmentWritten = false;
    m_lastSegmentPoints = 0;
    m_totalPointsWritten = 0;
    m_segmentCount = 0;
    return true;
}

bool TdmsWriter::writeInt16Segment(const QVector<const qint16 *> &channelPtrs,
                                   quint64 pointsPerChannel,
                                   QString *errOut)
{
    QVector<const void *> rawPtrs;
    rawPtrs.reserve(channelPtrs.size());
    for (const qint16 *ptr : channelPtrs) {
        rawPtrs.append(static_cast<const void *>(ptr));
    }
    return writeSegmentInternal(TdmsSampleType::Int16, rawPtrs, pointsPerChannel, errOut);
}

bool TdmsWriter::writeDoubleSegment(const QVector<const double *> &channelPtrs,
                                    quint64 pointsPerChannel,
                                    QString *errOut)
{
    QVector<const void *> rawPtrs;
    rawPtrs.reserve(channelPtrs.size());
    for (const double *ptr : channelPtrs) {
        rawPtrs.append(static_cast<const void *>(ptr));
    }
    return writeSegmentInternal(TdmsSampleType::Float64, rawPtrs, pointsPerChannel, errOut);
}

bool TdmsWriter::close(QString *errOut)
{
    if (!m_isOpen || !m_file) {
        setError(errOut, QStringLiteral("TdmsWriter is not open."));
        return false;
    }

    bool ok = true;
    if (!m_firstSegmentWritten) {
        ok = writeEmptyMetadataSegment(errOut);
    } else if (m_segmentCount > 1) {
        ok = patchWfSamplesInHeader(errOut);
    }

    if (ok) {
        if (!m_file->commit()) {
            setError(errOut,
                     QStringLiteral("Failed to commit TDMS file: %1").arg(m_file->errorString()));
            ok = false;
        }
    } else {
        m_file->cancelWriting();
    }

    m_file.reset();
    m_isOpen = false;
    return ok;
}

void TdmsWriter::cancel()
{
    if (m_file) {
        if (m_isOpen) {
            m_file->cancelWriting();
        }
        m_file.reset();
    }
    m_isOpen = false;
}

bool TdmsWriter::isOpen() const
{
    return m_isOpen;
}

quint64 TdmsWriter::totalPointsWritten() const
{
    return m_totalPointsWritten;
}

quint64 TdmsWriter::segmentCount() const
{
    return m_segmentCount;
}

bool TdmsWriter::writeSegmentInternal(TdmsSampleType expectedType,
                                      const QVector<const void *> &channelPtrs,
                                      quint64 pointsPerChannel,
                                      QString *errOut)
{
    if (!m_isOpen || !m_file) {
        setError(errOut, QStringLiteral("TdmsWriter is not open."));
        return false;
    }
    if (channelPtrs.size() != m_channels.size()) {
        setError(errOut,
                 QStringLiteral("Channel pointer count (%1) does not match configured channels (%2).")
                     .arg(channelPtrs.size())
                     .arg(m_channels.size()));
        return false;
    }
    for (int i = 0; i < m_channels.size(); ++i) {
        if (m_channels.at(i).sampleType != expectedType) {
            setError(errOut,
                     QStringLiteral("Channel '%1' sample type does not match write call.")
                         .arg(m_channels.at(i).name));
            return false;
        }
    }
    if (pointsPerChannel == 0) {
        return true;
    }
    for (int i = 0; i < channelPtrs.size(); ++i) {
        if (!channelPtrs.at(i)) {
            setError(errOut,
                     QStringLiteral("Null data pointer for TDMS channel %1.").arg(i));
            return false;
        }
    }

    const quint64 elemBytes = sampleByteSize(expectedType);
    const quint64 maxPoints =
        static_cast<quint64>(std::numeric_limits<qint64>::max()) / elemBytes;
    if (pointsPerChannel > maxPoints) {
        setError(errOut, QStringLiteral("Segment byte size exceeds 64-bit limit."));
        return false;
    }
    const quint64 bytesPerChannel = pointsPerChannel * elemBytes;
    const quint64 numChannels = static_cast<quint64>(m_channels.size());
    if (bytesPerChannel > std::numeric_limits<quint64>::max() / numChannels) {
        setError(errOut, QStringLiteral("Total segment raw size overflows 64-bit integer."));
        return false;
    }
    const quint64 totalRawBytes = bytesPerChannel * numChannels;

    QByteArray meta;
    quint32 tocMask = kTocMetaData | kTocRawData;
    QVector<qint64> wfSamplesRelOffsets;
    const qint64 segStartPos = m_file->pos();

    if (!m_firstSegmentWritten) {
        tocMask |= kTocNewObjList;
        meta = buildFirstSegmentMeta(pointsPerChannel, true, &wfSamplesRelOffsets);
    } else {
        const bool matchPrev = (pointsPerChannel == m_lastSegmentPoints);
        meta = buildContinuationMeta(pointsPerChannel, matchPrev);
    }

    const quint64 metaSize = static_cast<quint64>(meta.size());
    const quint64 nextSegmentOffset = metaSize + totalRawBytes;
    const QByteArray leadIn = buildLeadIn(tocMask, nextSegmentOffset, metaSize);

    if (!writeAllBytes(leadIn.constData(), leadIn.size(), errOut)) {
        return false;
    }
    if (!writeAllBytes(meta.constData(), meta.size(), errOut)) {
        return false;
    }

    // Channel-major (non-interleaved) raw data payload.
    // Native x86/x86_64 Windows is little-endian; on big-endian hosts we would byte-swap.
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
    for (int i = 0; i < channelPtrs.size(); ++i) {
        if (!writeAllBytes(static_cast<const char *>(channelPtrs.at(i)),
                           static_cast<qint64>(bytesPerChannel),
                           errOut)) {
            return false;
        }
    }
#else
    QByteArray scratch;
    scratch.resize(static_cast<int>(bytesPerChannel));
    for (int i = 0; i < channelPtrs.size(); ++i) {
        if (expectedType == TdmsSampleType::Int16) {
            const qint16 *src = static_cast<const qint16 *>(channelPtrs.at(i));
            qint16 *dst = reinterpret_cast<qint16 *>(scratch.data());
            for (quint64 k = 0; k < pointsPerChannel; ++k) {
                dst[k] = qToLittleEndian(src[k]);
            }
        } else {
            const quint64 *src = static_cast<const quint64 *>(channelPtrs.at(i));
            quint64 *dst = reinterpret_cast<quint64 *>(scratch.data());
            for (quint64 k = 0; k < pointsPerChannel; ++k) {
                dst[k] = qToLittleEndian(src[k]);
            }
        }
        if (!writeAllBytes(scratch.constData(), scratch.size(), errOut)) {
            return false;
        }
    }
#endif

    if (!m_firstSegmentWritten) {
        m_wfSamplesFileOffsets.clear();
        m_wfSamplesFileOffsets.reserve(wfSamplesRelOffsets.size());
        for (qint64 relOff : wfSamplesRelOffsets) {
            m_wfSamplesFileOffsets.append(segStartPos + kLeadInSize + relOff);
        }
        m_firstSegmentWritten = true;
    }

    m_lastSegmentPoints = pointsPerChannel;
    m_totalPointsWritten += pointsPerChannel;
    m_segmentCount += 1;
    return true;
}

bool TdmsWriter::writeEmptyMetadataSegment(QString *errOut)
{
    QVector<qint64> unusedOffsets;
    const QByteArray meta = buildFirstSegmentMeta(0, false, &unusedOffsets);
    const quint64 metaSize = static_cast<quint64>(meta.size());
    const quint32 tocMask = kTocMetaData | kTocNewObjList;
    const QByteArray leadIn = buildLeadIn(tocMask, metaSize, metaSize);

    if (!writeAllBytes(leadIn.constData(), leadIn.size(), errOut)) {
        return false;
    }
    if (!writeAllBytes(meta.constData(), meta.size(), errOut)) {
        return false;
    }
    m_firstSegmentWritten = true;
    m_segmentCount += 1;
    return true;
}

bool TdmsWriter::patchWfSamplesInHeader(QString *errOut)
{
    if (m_wfSamplesFileOffsets.isEmpty()) {
        return true;
    }
    const qint64 endPos = m_file->pos();
    const qint64 totalSamplesLE = qToLittleEndian(static_cast<qint64>(m_totalPointsWritten));

    for (qint64 offset : m_wfSamplesFileOffsets) {
        if (!m_file->seek(offset)) {
            setError(errOut,
                     QStringLiteral("Failed to seek to wf_samples offset %1: %2")
                         .arg(offset)
                         .arg(m_file->errorString()));
            return false;
        }
        if (!writeAllBytes(reinterpret_cast<const char *>(&totalSamplesLE),
                           sizeof(totalSamplesLE),
                           errOut)) {
            return false;
        }
    }

    if (!m_file->seek(endPos)) {
        setError(errOut,
                 QStringLiteral("Failed to restore TDMS file position: %1")
                     .arg(m_file->errorString()));
        return false;
    }
    return true;
}

bool TdmsWriter::writeAllToDevice(QIODevice *device, const char *data, qint64 len, QString *errOut)
{
    if (!device) {
        setError(errOut, QStringLiteral("TDMS write error: device is null"));
        return false;
    }
    qint64 written = 0;
    while (written < len) {
        const qint64 n = device->write(data + written, len - written);
        if (n <= 0) {
            const QString detail = device->errorString().isEmpty()
                ? QStringLiteral("zero bytes written")
                : device->errorString();
            setError(errOut, QStringLiteral("TDMS write error: %1").arg(detail));
            return false;
        }
        written += n;
    }
    return true;
}

bool TdmsWriter::writeAllBytes(const char *data, qint64 len, QString *errOut)
{
    return writeAllToDevice(m_file.get(), data, len, errOut);
}

QByteArray TdmsWriter::buildFirstSegmentMeta(quint64 pointsPerChannel,
                                             bool hasRawData,
                                             QVector<qint64> *wfSamplesRelOffsets) const
{
    QByteArray meta;
    meta.reserve(1024 + m_channels.size() * 512);

    // Objects: Root ("/") + Group ("/'Group'") + N Channels
    const quint32 objectCount = static_cast<quint32>(2 + m_channels.size());
    appendU32LE(meta, objectCount);

    // 1. Root object "/"
    appendTdmsString(meta, QStringLiteral("/"));
    appendU32LE(meta, kRawDataIndexNone);

    QVector<TdmsProperty> rootProps;
    rootProps.reserve(10 + m_fileMeta.extraProps.size());
    if (!m_fileMeta.title.isEmpty()) {
        rootProps.append(TdmsProperty::fromString(QStringLiteral("name"), m_fileMeta.title));
    }
    if (!m_fileMeta.description.isEmpty()) {
        rootProps.append(TdmsProperty::fromString(QStringLiteral("description"), m_fileMeta.description));
    }
    if (!m_fileMeta.author.isEmpty()) {
        rootProps.append(TdmsProperty::fromString(QStringLiteral("author"), m_fileMeta.author));
    }
    if (!m_fileMeta.deviceId.isEmpty()) {
        rootProps.append(TdmsProperty::fromString(QStringLiteral("device_id"), m_fileMeta.deviceId));
    }
    if (!m_fileMeta.boardModel.isEmpty()) {
        rootProps.append(TdmsProperty::fromString(QStringLiteral("board_model"), m_fileMeta.boardModel));
    }
    if (!m_fileMeta.timeSource.isEmpty()) {
        rootProps.append(TdmsProperty::fromString(QStringLiteral("time_source"), m_fileMeta.timeSource));
    }
    rootProps.append(TdmsProperty::fromUInt64(QStringLiteral("sync_uncertainty_ns"),
                                              m_fileMeta.syncUncertaintyNs));
    if (!m_fileMeta.timeScale.isEmpty()) {
        rootProps.append(TdmsProperty::fromString(QStringLiteral("time_scale"), m_fileMeta.timeScale));
    }
    rootProps.append(TdmsProperty::fromInt32(QStringLiteral("tai_minus_utc_s"),
                                             m_fileMeta.taiMinusUtcS));
    for (const TdmsProperty &extra : m_fileMeta.extraProps) {
        rootProps.append(extra);
    }

    appendU32LE(meta, static_cast<quint32>(rootProps.size()));
    for (const TdmsProperty &prop : rootProps) {
        appendProperty(meta, prop);
    }

    // 2. Group object "/'Group'"
    appendTdmsString(meta, m_groupPath);
    appendU32LE(meta, kRawDataIndexNone);
    appendU32LE(meta, 0u); // 0 group properties

    // 3. Channel objects
    if (wfSamplesRelOffsets) {
        wfSamplesRelOffsets->clear();
        wfSamplesRelOffsets->reserve(m_channels.size());
    }

    for (int i = 0; i < m_channels.size(); ++i) {
        const TdmsChannelDef &ch = m_channels.at(i);
        appendTdmsString(meta, m_channelPaths.at(i));

        if (hasRawData) {
            appendU32LE(meta, kRawDataIndexFixedLen);
            appendU32LE(meta, static_cast<quint32>(ch.sampleType));
            appendU32LE(meta, kArrayDimension1D);
            appendU64LE(meta, pointsPerChannel);
        } else {
            appendU32LE(meta, kRawDataIndexNone);
        }

        QVector<TdmsProperty> chProps;
        chProps.reserve(16 + ch.extraProps.size());

        // Standard NI Waveform properties
        chProps.append(TdmsProperty::fromTimestamp(QStringLiteral("wf_start_time"),
                                                   unixUtcNsToNiTimestamp(ch.startUtcEpochNs)));
        chProps.append(TdmsProperty::fromDouble(QStringLiteral("wf_start_offset"),
                                                ch.startOffsetSec));
        chProps.append(TdmsProperty::fromDouble(QStringLiteral("wf_increment"),
                                                1.0 / ch.sampleRateHz));
        const int wfSamplesIndex = chProps.size();
        chProps.append(TdmsProperty::fromInt64(QStringLiteral("wf_samples"),
                                               static_cast<qint64>(pointsPerChannel)));
        chProps.append(TdmsProperty::fromString(QStringLiteral("wf_xname"),
                                                QStringLiteral("Time")));
        chProps.append(TdmsProperty::fromString(QStringLiteral("wf_xunit_string"),
                                                QStringLiteral("s")));
        if (!ch.unitString.isEmpty()) {
            chProps.append(TdmsProperty::fromString(QStringLiteral("unit_string"),
                                                    ch.unitString));
        }

        // Standard NI Linear Scaling properties for raw Int16 channels
        if (ch.sampleType == TdmsSampleType::Int16 && ch.applyNiLinearScale) {
            chProps.append(TdmsProperty::fromString(QStringLiteral("NI_Scaling_Status"),
                                                    QStringLiteral("unscaled")));
            chProps.append(TdmsProperty::fromInt32(QStringLiteral("NI_Number_Of_Scales"), 1));
            chProps.append(TdmsProperty::fromString(QStringLiteral("NI_Scale[0]_Scale_Type"),
                                                    QStringLiteral("Linear")));
            chProps.append(TdmsProperty::fromDouble(QStringLiteral("NI_Scale[0]_Linear_Slope"),
                                                    ch.scaleVPerLsb));
            chProps.append(TdmsProperty::fromDouble(QStringLiteral("NI_Scale[0]_Linear_Y_Intercept"),
                                                    ch.offsetV));
            chProps.append(TdmsProperty::fromInt32(QStringLiteral("NI_Scale[0]_Linear_Input_Source"),
                                                   static_cast<qint32>(0xFFFFFFFFu)));
        }

        for (const TdmsProperty &extra : ch.extraProps) {
            chProps.append(extra);
        }

        appendU32LE(meta, static_cast<quint32>(chProps.size()));
        for (int p = 0; p < chProps.size(); ++p) {
            if (p == wfSamplesIndex && wfSamplesRelOffsets) {
                // Record exact byte offset of the 8-byte int64 value of wf_samples
                // relative to the start of the metadata section.
                const QByteArray nameUtf8 = chProps.at(p).name.toUtf8();
                const qint64 valueRelOffset =
                    static_cast<qint64>(meta.size()) + 4 + nameUtf8.size() + 4;
                wfSamplesRelOffsets->append(valueRelOffset);
            }
            appendProperty(meta, chProps.at(p));
        }
    }

    return meta;
}

QByteArray TdmsWriter::buildContinuationMeta(quint64 pointsPerChannel, bool matchPrevIndex) const
{
    QByteArray meta;
    meta.reserve(m_channels.size() * 64);

    appendU32LE(meta, static_cast<quint32>(m_channels.size()));
    for (int i = 0; i < m_channels.size(); ++i) {
        appendTdmsString(meta, m_channelPaths.at(i));
        if (matchPrevIndex) {
            appendU32LE(meta, kRawDataIndexMatchPrev);
        } else {
            appendU32LE(meta, kRawDataIndexFixedLen);
            appendU32LE(meta, static_cast<quint32>(m_channels.at(i).sampleType));
            appendU32LE(meta, kArrayDimension1D);
            appendU64LE(meta, pointsPerChannel);
        }
        appendU32LE(meta, 0u); // 0 updated properties
    }
    return meta;
}
