#include "tdms_reader.h"

#include <QFile>
#include <QHash>
#include <QRegularExpression>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace {

constexpr qint64  kLeadInSize = 28;
constexpr quint32 kTocMetaData        = 1u << 1;
constexpr quint32 kTocNewObjList      = 1u << 2;
constexpr quint32 kTocRawData         = 1u << 3;
constexpr quint32 kTocInterleavedData = 1u << 5;
constexpr quint32 kTocBigEndian       = 1u << 6;
constexpr quint32 kTocDAQmxRawData    = 1u << 7;

constexpr quint32 kRawDataIndexNone      = 0xFFFFFFFFu;
constexpr quint32 kRawDataIndexMatchPrev = 0x00000000u;
constexpr quint32 kRawDataIndexDAQmx1    = 0x69120000u;
constexpr quint32 kRawDataIndexDAQmx2    = 0x69130000u;

constexpr quint32 kTdmsTypeVoid        = 0x00u;
constexpr quint32 kTdmsTypeI8          = 0x01u;
constexpr quint32 kTdmsTypeI16         = 0x02u;
constexpr quint32 kTdmsTypeI32         = 0x03u;
constexpr quint32 kTdmsTypeI64         = 0x04u;
constexpr quint32 kTdmsTypeU8          = 0x05u;
constexpr quint32 kTdmsTypeU16         = 0x06u;
constexpr quint32 kTdmsTypeU32         = 0x07u;
constexpr quint32 kTdmsTypeU64         = 0x08u;
constexpr quint32 kTdmsTypeSingleFloat = 0x09u;
constexpr quint32 kTdmsTypeDoubleFloat = 0x0Au;
constexpr quint32 kTdmsTypeSingleUnit  = 0x19u;
constexpr quint32 kTdmsTypeDoubleUnit  = 0x1Au;
constexpr quint32 kTdmsTypeString      = 0x20u;
constexpr quint32 kTdmsTypeBoolean     = 0x21u;
constexpr quint32 kTdmsTypeTimeStamp   = 0x44u;
constexpr quint32 kTdmsTypeComplexSgl  = 0x08000Cu;
constexpr quint32 kTdmsTypeComplexDbl  = 0x10000Du;

constexpr quint64 kUnlimitedOffset = 0xFFFFFFFFFFFFFFFFULL;

template <typename T>
T readScalar(const char *p, bool bigEndian)
{
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return bigEndian ? qFromBigEndian(v) : qFromLittleEndian(v);
}

float readFloat32(const char *p, bool bigEndian)
{
    const quint32 bits = readScalar<quint32>(p, bigEndian);
    float f = 0.0f;
    static_assert(sizeof(f) == sizeof(bits), "float must be 32-bit");
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

double readFloat64(const char *p, bool bigEndian)
{
    const quint64 bits = readScalar<quint64>(p, bigEndian);
    double d = 0.0;
    static_assert(sizeof(d) == sizeof(bits), "double must be 64-bit");
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

quint64 numericElemSize(quint32 tdmsType)
{
    switch (tdmsType) {
    case kTdmsTypeI8:
    case kTdmsTypeU8:
    case kTdmsTypeBoolean:
        return 1u;
    case kTdmsTypeI16:
    case kTdmsTypeU16:
        return 2u;
    case kTdmsTypeI32:
    case kTdmsTypeU32:
    case kTdmsTypeSingleFloat:
    case kTdmsTypeSingleUnit:
        return 4u;
    case kTdmsTypeI64:
    case kTdmsTypeU64:
    case kTdmsTypeDoubleFloat:
    case kTdmsTypeDoubleUnit:
        return 8u;
    default:
        return 0u;
    }
}

TdmsReadDataType toReadDataType(quint32 tdmsType)
{
    switch (tdmsType) {
    case kTdmsTypeI8:          return TdmsReadDataType::Int8;
    case kTdmsTypeI16:         return TdmsReadDataType::Int16;
    case kTdmsTypeI32:         return TdmsReadDataType::Int32;
    case kTdmsTypeI64:         return TdmsReadDataType::Int64;
    case kTdmsTypeU8:          return TdmsReadDataType::UInt8;
    case kTdmsTypeU16:         return TdmsReadDataType::UInt16;
    case kTdmsTypeU32:         return TdmsReadDataType::UInt32;
    case kTdmsTypeU64:         return TdmsReadDataType::UInt64;
    case kTdmsTypeSingleFloat:
    case kTdmsTypeSingleUnit:  return TdmsReadDataType::Float32;
    case kTdmsTypeDoubleFloat:
    case kTdmsTypeDoubleUnit:  return TdmsReadDataType::Float64;
    default:                   return TdmsReadDataType::Unknown;
    }
}

double decodeNumericToDouble(const char *p, quint32 tdmsType, bool bigEndian)
{
    switch (tdmsType) {
    case kTdmsTypeI8:          return double(static_cast<qint8>(p[0]));
    case kTdmsTypeU8:
    case kTdmsTypeBoolean:     return double(static_cast<quint8>(p[0]));
    case kTdmsTypeI16:         return double(readScalar<qint16>(p, bigEndian));
    case kTdmsTypeU16:         return double(readScalar<quint16>(p, bigEndian));
    case kTdmsTypeI32:         return double(readScalar<qint32>(p, bigEndian));
    case kTdmsTypeU32:         return double(readScalar<quint32>(p, bigEndian));
    case kTdmsTypeI64:         return double(readScalar<qint64>(p, bigEndian));
    case kTdmsTypeU64:         return double(readScalar<quint64>(p, bigEndian));
    case kTdmsTypeSingleFloat:
    case kTdmsTypeSingleUnit:  return double(readFloat32(p, bigEndian));
    case kTdmsTypeDoubleFloat:
    case kTdmsTypeDoubleUnit:  return readFloat64(p, bigEndian);
    default:                   return 0.0;
    }
}

struct MetaCursor {
    const char *data = nullptr;
    qint64 size = 0;
    qint64 pos = 0;
    bool bigEndian = false;

    bool has(qint64 n) const { return n >= 0 && pos <= size && (size - pos) >= n; }

    template <typename T>
    bool read(T &out)
    {
        if (!has(qint64(sizeof(T)))) return false;
        out = readScalar<T>(data + pos, bigEndian);
        pos += qint64(sizeof(T));
        return true;
    }

    bool readString(QString &out)
    {
        quint32 len = 0;
        if (!read(len)) return false;
        if (!has(qint64(len))) return false;
        out = QString::fromUtf8(data + pos, int(len));
        pos += qint64(len);
        return true;
    }

    bool skip(qint64 n)
    {
        if (!has(n)) return false;
        pos += n;
        return true;
    }
};

bool readTdmsProperty(MetaCursor &cur, TdmsProperty &outProp, bool &supported)
{
    supported = true;
    QString name;
    quint32 type = 0;
    if (!cur.readString(name) || !cur.read(type))
        return false;
    outProp = TdmsProperty();
    outProp.name = name;

    switch (type) {
    case kTdmsTypeVoid:
        supported = false;
        return true;
    case kTdmsTypeI8: {
        qint8 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::Int32;
        outProp.int32Value = qint32(v);
        return true;
    }
    case kTdmsTypeI16: {
        qint16 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::Int32;
        outProp.int32Value = qint32(v);
        return true;
    }
    case kTdmsTypeI32: {
        qint32 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::Int32;
        outProp.int32Value = v;
        return true;
    }
    case kTdmsTypeI64: {
        qint64 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::Int64;
        outProp.int64Value = v;
        return true;
    }
    case kTdmsTypeU8: {
        quint8 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::UInt32;
        outProp.uint32Value = quint32(v);
        return true;
    }
    case kTdmsTypeU16: {
        quint16 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::UInt32;
        outProp.uint32Value = quint32(v);
        return true;
    }
    case kTdmsTypeU32: {
        quint32 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::UInt32;
        outProp.uint32Value = v;
        return true;
    }
    case kTdmsTypeU64: {
        quint64 v = 0;
        if (!cur.read(v)) return false;
        outProp.type = TdmsPropertyType::UInt64;
        outProp.uint64Value = v;
        return true;
    }
    case kTdmsTypeSingleFloat:
    case kTdmsTypeSingleUnit: {
        if (!cur.has(4)) return false;
        outProp.type = TdmsPropertyType::Double;
        outProp.doubleValue = double(readFloat32(cur.data + cur.pos, cur.bigEndian));
        cur.pos += 4;
        return true;
    }
    case kTdmsTypeDoubleFloat:
    case kTdmsTypeDoubleUnit: {
        if (!cur.has(8)) return false;
        outProp.type = TdmsPropertyType::Double;
        outProp.doubleValue = readFloat64(cur.data + cur.pos, cur.bigEndian);
        cur.pos += 8;
        return true;
    }
    case kTdmsTypeString: {
        QString s;
        if (!cur.readString(s)) return false;
        outProp.type = TdmsPropertyType::String;
        outProp.stringValue = s;
        return true;
    }
    case kTdmsTypeBoolean: {
        quint8 b = 0;
        if (!cur.read(b)) return false;
        outProp.type = TdmsPropertyType::Boolean;
        outProp.boolValue = (b != 0);
        return true;
    }
    case kTdmsTypeTimeStamp: {
        if (!cur.has(16)) return false;
        TdmsNiTimestamp ts;
        if (cur.bigEndian) {
            ts.seconds = readScalar<qint64>(cur.data + cur.pos, true);
            ts.fractions = readScalar<quint64>(cur.data + cur.pos + 8, true);
        } else {
            ts.fractions = readScalar<quint64>(cur.data + cur.pos, false);
            ts.seconds = readScalar<qint64>(cur.data + cur.pos + 8, false);
        }
        cur.pos += 16;
        outProp.type = TdmsPropertyType::TimeStamp;
        outProp.timestampValue = ts;
        return true;
    }
    case kTdmsTypeComplexSgl:
        supported = false;
        return cur.skip(8);
    case kTdmsTypeComplexDbl:
        supported = false;
        return cur.skip(16);
    default:
        return false;
    }
}

bool propToDouble(const QMap<QString, TdmsProperty> &props, const QString &key, double &out)
{
    const auto it = props.constFind(key);
    if (it == props.constEnd()) return false;
    switch (it->type) {
    case TdmsPropertyType::Double: out = it->doubleValue; return true;
    case TdmsPropertyType::Int32:  out = double(it->int32Value); return true;
    case TdmsPropertyType::Int64:  out = double(it->int64Value); return true;
    case TdmsPropertyType::UInt32: out = double(it->uint32Value); return true;
    case TdmsPropertyType::UInt64: out = double(it->uint64Value); return true;
    default: return false;
    }
}

bool propToInt64(const QMap<QString, TdmsProperty> &props, const QString &key, qint64 &out)
{
    const auto it = props.constFind(key);
    if (it == props.constEnd()) return false;
    switch (it->type) {
    case TdmsPropertyType::Int64:  out = it->int64Value; return true;
    case TdmsPropertyType::Int32:  out = qint64(it->int32Value); return true;
    case TdmsPropertyType::UInt32: out = qint64(it->uint32Value); return true;
    case TdmsPropertyType::UInt64: out = qint64(it->uint64Value); return true;
    case TdmsPropertyType::Double: out = qint64(std::llround(it->doubleValue)); return true;
    default: return false;
    }
}

bool propToUInt64(const QMap<QString, TdmsProperty> &props, const QString &key, quint64 &out)
{
    const auto it = props.constFind(key);
    if (it == props.constEnd()) return false;
    switch (it->type) {
    case TdmsPropertyType::UInt64: out = it->uint64Value; return true;
    case TdmsPropertyType::UInt32: out = quint64(it->uint32Value); return true;
    case TdmsPropertyType::Int64:  out = it->int64Value >= 0 ? quint64(it->int64Value) : 0ULL; return true;
    case TdmsPropertyType::Int32:  out = it->int32Value >= 0 ? quint64(it->int32Value) : 0ULL; return true;
    default: return false;
    }
}

bool propToString(const QMap<QString, TdmsProperty> &props, const QString &key, QString &out)
{
    const auto it = props.constFind(key);
    if (it == props.constEnd() || it->type != TdmsPropertyType::String) return false;
    out = it->stringValue;
    return true;
}

bool propToBool(const QMap<QString, TdmsProperty> &props, const QString &key, bool &out)
{
    const auto it = props.constFind(key);
    if (it == props.constEnd()) return false;
    if (it->type == TdmsPropertyType::Boolean) { out = it->boolValue; return true; }
    if (it->type == TdmsPropertyType::Int32)   { out = (it->int32Value != 0); return true; }
    if (it->type == TdmsPropertyType::UInt32)  { out = (it->uint32Value != 0); return true; }
    return false;
}

struct ObjectState {
    QString path;
    QMap<QString, TdmsProperty> props;
    bool hasRawDesc = false;
    quint32 dataType = 0;
    quint64 numValues = 0;
    quint64 totalStringBytes = 0;
    int channelVecIdx = -1; // index into result.channels if this object is a channel
};

int parseChannelIndexFromName(const QString &name)
{
    static const QRegularExpression re(QStringLiteral("^(?:CH|Ch|ch)(\\d{1,2})(?:$|[^0-9])"));
    const QRegularExpressionMatch m = re.match(name.trimmed());
    if (!m.hasMatch()) return -1;
    bool ok = false;
    const int idx = m.captured(1).toInt(&ok);
    return (ok && idx >= 0 && idx < 32) ? idx : -1;
}

bool readExact(QFile &f, char *dst, qint64 len)
{
    qint64 got = 0;
    while (got < len) {
        const qint64 n = f.read(dst + got, len - got);
        if (n <= 0) return false;
        got += n;
    }
    return true;
}

} // namespace

bool TdmsReader::isTdmsFile(const QString &filePath)
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray magic = f.read(4);
    return magic == QByteArrayLiteral("TDSm");
}

QStringList TdmsReader::parseObjectPath(const QString &path)
{
    QStringList parts;
    if (path.isEmpty() || path == QLatin1String("/"))
        return parts;

    int i = 0;
    const int n = path.size();
    while (i < n) {
        if (path.at(i) == QLatin1Char('/')) {
            ++i;
            if (i >= n) break;
        }
        if (path.at(i) == QLatin1Char('\'')) {
            ++i;
            QString comp;
            while (i < n) {
                if (path.at(i) == QLatin1Char('\'')) {
                    if (i + 1 < n && path.at(i + 1) == QLatin1Char('\'')) {
                        comp.append(QLatin1Char('\''));
                        i += 2;
                    } else {
                        ++i;
                        break;
                    }
                } else {
                    comp.append(path.at(i));
                    ++i;
                }
            }
            parts.append(comp);
        } else {
            const int slash = path.indexOf(QLatin1Char('/'), i);
            if (slash < 0) {
                parts.append(path.mid(i));
                break;
            }
            parts.append(path.mid(i, slash - i));
            i = slash;
        }
    }
    return parts;
}

TdmsReadResult TdmsReader::readFile(const QString &filePath, quint64 maxPointsPerChannel)
{
    TdmsReadResult res;
    if (filePath.isEmpty()) {
        res.error = QStringLiteral("TDMS 文件路径为空");
        return res;
    }

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        res.error = QStringLiteral("无法打开 TDMS 文件：%1").arg(file.errorString());
        return res;
    }
    const qint64 fileSize = file.size();
    if (fileSize < kLeadInSize) {
        res.error = QStringLiteral("TDMS 文件过短（不足 28 字节文件头）");
        return res;
    }

    QHash<QString, ObjectState> objects;
    QVector<QString> activeRawPaths;
    qint64 segStart = 0;

    while (segStart + kLeadInSize <= fileSize) {
        if (!file.seek(segStart)) {
            res.error = QStringLiteral("TDMS 寻址失败（偏移 %1）").arg(segStart);
            return res;
        }
        char leadIn[kLeadInSize];
        if (!readExact(file, leadIn, kLeadInSize)) {
            res.error = QStringLiteral("TDMS 读取分段头失败");
            return res;
        }
        if (std::memcmp(leadIn, "TDSm", 4) != 0) {
            if (res.segmentCount == 0) {
                res.error = QStringLiteral("不是有效的 NI TDMS 文件（缺少 TDSm 魔数）");
                return res;
            }
            // Trailing incomplete bytes after valid segments (e.g. abrupt power loss): stop gracefully
            break;
        }

        const quint32 tocMask = readScalar<quint32>(leadIn + 4, false);
        const bool bigEndian = (tocMask & kTocBigEndian) != 0;
        const bool hasMeta = (tocMask & kTocMetaData) != 0;
        const bool newObjList = (tocMask & kTocNewObjList) != 0;
        const bool hasRaw = (tocMask & kTocRawData) != 0;
        const bool interleaved = (tocMask & kTocInterleavedData) != 0;

        if (tocMask & kTocDAQmxRawData) {
            res.error = QStringLiteral("暂不支持 DAQmx 专用压缩 TDMS 原始段");
            return res;
        }

        const quint32 version = readScalar<quint32>(leadIn + 8, bigEndian);
        if (version != 4713u && version != 4712u) {
            res.error = QStringLiteral("不支持的 TDMS 版本号：%1").arg(version);
            return res;
        }

        const quint64 nextSegOff = readScalar<quint64>(leadIn + 12, bigEndian);
        const quint64 rawDataOff = readScalar<quint64>(leadIn + 20, bigEndian);

        const qint64 dataBase = segStart + kLeadInSize;
        qint64 nextSegPos = fileSize;
        if (nextSegOff != kUnlimitedOffset) {
            if (nextSegOff > quint64(fileSize - dataBase)) {
                // Truncated tail segment (power-loss recovery): clamp to available file size
                nextSegPos = fileSize;
            } else {
                nextSegPos = dataBase + qint64(nextSegOff);
            }
        }
        if (rawDataOff > quint64(nextSegPos - dataBase)) {
            if (res.segmentCount == 0) {
                res.error = QStringLiteral("TDMS 分段元数据偏移越界");
                return res;
            }
            break;
        }
        const qint64 rawStartPos = dataBase + qint64(rawDataOff);

        // 1. Parse metadata section
        if (hasMeta && rawDataOff > 0) {
            QByteArray metaBuf;
            if (rawDataOff > 128ULL * 1024ULL * 1024ULL) {
                res.error = QStringLiteral("TDMS 元数据段异常过大");
                return res;
            }
            metaBuf.resize(int(rawDataOff));
            if (!readExact(file, metaBuf.data(), qint64(rawDataOff))) {
                res.error = QStringLiteral("TDMS 读取元数据失败");
                return res;
            }

            MetaCursor cur;
            cur.data = metaBuf.constData();
            cur.size = metaBuf.size();
            cur.pos = 0;
            cur.bigEndian = bigEndian;

            quint32 objCount = 0;
            if (!cur.read(objCount)) {
                res.error = QStringLiteral("TDMS 元数据对象计数损坏");
                return res;
            }

            QVector<QString> segRawPaths;
            for (quint32 oi = 0; oi < objCount; ++oi) {
                QString objPath;
                quint32 rawIdx = 0;
                if (!cur.readString(objPath) || !cur.read(rawIdx)) {
                    res.error = QStringLiteral("TDMS 元数据对象头损坏");
                    return res;
                }

                ObjectState &st = objects[objPath];
                if (st.path.isEmpty()) {
                    st.path = objPath;
                    const QStringList comps = parseObjectPath(objPath);
                    if (comps.size() == 2) {
                        TdmsChannelData ch;
                        ch.groupName = comps.at(0);
                        ch.name = comps.at(1);
                        ch.path = objPath;
                        st.channelVecIdx = res.channels.size();
                        res.channels.append(ch);
                    }
                }

                bool hasActiveRawInSeg = false;
                if (rawIdx == kRawDataIndexNone) {
                    // No raw data in this segment for this object
                } else if (rawIdx == kRawDataIndexMatchPrev) {
                    if (!st.hasRawDesc) {
                        res.error = QStringLiteral("TDMS 对象 '%1' 引用了不存在的前序原始数据索引").arg(objPath);
                        return res;
                    }
                    hasActiveRawInSeg = true;
                } else if (rawIdx == kRawDataIndexDAQmx1 || rawIdx == kRawDataIndexDAQmx2) {
                    res.error = QStringLiteral("暂不支持 DAQmx 专用原始数据索引");
                    return res;
                } else {
                    quint32 dtype = 0;
                    quint32 dim = 0;
                    quint64 count = 0;
                    if (!cur.read(dtype) || !cur.read(dim) || !cur.read(count)) {
                        res.error = QStringLiteral("TDMS 原始数据索引损坏");
                        return res;
                    }
                    quint64 strBytes = 0;
                    if (dtype == kTdmsTypeString) {
                        if (!cur.read(strBytes)) {
                            res.error = QStringLiteral("TDMS 字符串数据索引长度损坏");
                            return res;
                        }
                    }
                    if (dim != 1u) {
                        res.error = QStringLiteral("不支持非 1 维 TDMS 通道数据（dim=%1）").arg(dim);
                        return res;
                    }
                    st.hasRawDesc = true;
                    st.dataType = dtype;
                    st.numValues = count;
                    st.totalStringBytes = strBytes;
                    hasActiveRawInSeg = true;

                    if (st.channelVecIdx >= 0 && res.channels[st.channelVecIdx].dataType == TdmsReadDataType::Unknown) {
                        res.channels[st.channelVecIdx].dataType = toReadDataType(dtype);
                    }
                }

                if (hasActiveRawInSeg)
                    segRawPaths.append(objPath);

                quint32 propCount = 0;
                if (!cur.read(propCount)) {
                    res.error = QStringLiteral("TDMS 属性计数损坏");
                    return res;
                }
                for (quint32 pi = 0; pi < propCount; ++pi) {
                    TdmsProperty prop;
                    bool supported = false;
                    if (!readTdmsProperty(cur, prop, supported)) {
                        res.error = QStringLiteral("TDMS 属性解析失败（对象 %1）").arg(objPath);
                        return res;
                    }
                    if (supported)
                        st.props.insert(prop.name, prop);
                }
            }

            if (newObjList) {
                activeRawPaths = segRawPaths;
            } else {
                for (const QString &p : segRawPaths) {
                    if (!activeRawPaths.contains(p))
                        activeRawPaths.append(p);
                }
            }
        }

        // 2. Parse raw data section
        if (hasRaw && !activeRawPaths.isEmpty() && nextSegPos > rawStartPos) {
            const quint64 rawTotalBytes = quint64(nextSegPos - rawStartPos);
            quint64 chunkBytes = 0;
            bool allNumeric = true;
            for (const QString &p : activeRawPaths) {
                const ObjectState &st = objects.value(p);
                if (st.dataType == kTdmsTypeString) {
                    chunkBytes += st.totalStringBytes;
                    allNumeric = false;
                } else {
                    const quint64 esz = numericElemSize(st.dataType);
                    if (esz == 0) {
                        res.error = QStringLiteral("不支持的 TDMS 通道数据类型：%1").arg(st.dataType);
                        return res;
                    }
                    chunkBytes += st.numValues * esz;
                }
            }

            if (chunkBytes > 0) {
                const quint64 numChunks = rawTotalBytes / chunkBytes;
                if (!file.seek(rawStartPos)) {
                    res.error = QStringLiteral("TDMS 原始数据寻址失败");
                    return res;
                }

                if (!interleaved) {
                    QByteArray scratch;
                    for (quint64 ci = 0; ci < numChunks; ++ci) {
                        for (const QString &p : activeRawPaths) {
                            const ObjectState &st = objects.value(p);
                            if (st.dataType == kTdmsTypeString) {
                                if (!file.seek(file.pos() + qint64(st.totalStringBytes))) {
                                    res.error = QStringLiteral("TDMS 跳过字符串通道失败");
                                    return res;
                                }
                                continue;
                            }

                            const quint64 esz = numericElemSize(st.dataType);
                            const quint64 byteLen = st.numValues * esz;
                            if (st.channelVecIdx < 0) {
                                if (!file.seek(file.pos() + qint64(byteLen))) {
                                    res.error = QStringLiteral("TDMS 跳过非通道数据失败");
                                    return res;
                                }
                                continue;
                            }

                            TdmsChannelData &ch = res.channels[st.channelVecIdx];
                            ch.totalPointsAvailable += st.numValues;

                            const quint64 already = quint64(ch.loadedPointCount());
                            quint64 toLoad = st.numValues;
                            if (maxPointsPerChannel > 0) {
                                if (already >= maxPointsPerChannel) {
                                    toLoad = 0;
                                    res.truncated = true;
                                } else if (already + toLoad > maxPointsPerChannel) {
                                    toLoad = maxPointsPerChannel - already;
                                    res.truncated = true;
                                }
                            }

                            if (toLoad == 0) {
                                if (!file.seek(file.pos() + qint64(byteLen))) {
                                    res.error = QStringLiteral("TDMS 跳过截断区间失败");
                                    return res;
                                }
                                continue;
                            }

                            if (toLoad > quint64(std::numeric_limits<int>::max() - int(already))) {
                                res.error = QStringLiteral("单通道加载样点数超出内存容器上限");
                                return res;
                            }

                            const quint64 readBytes = toLoad * esz;
                            const quint64 skipTail = byteLen - readBytes;

                            if (st.dataType == kTdmsTypeI16) {
                                const int oldSz = ch.rawInt16.size();
                                ch.rawInt16.resize(oldSz + int(toLoad));
                                if (!readExact(file, reinterpret_cast<char *>(ch.rawInt16.data() + oldSz),
                                               qint64(readBytes))) {
                                    res.error = QStringLiteral("TDMS 读取 Int16 样点失败");
                                    return res;
                                }
                                if (bigEndian || Q_BYTE_ORDER != Q_LITTLE_ENDIAN) {
                                    qint16 *dst = ch.rawInt16.data() + oldSz;
                                    for (quint64 k = 0; k < toLoad; ++k) {
                                        dst[k] = bigEndian ? qFromBigEndian(dst[k]) : qFromLittleEndian(dst[k]);
                                    }
                                }
                            } else if ((st.dataType == kTdmsTypeDoubleFloat || st.dataType == kTdmsTypeDoubleUnit) &&
                                       !bigEndian && Q_BYTE_ORDER == Q_LITTLE_ENDIAN) {
                                const int oldSz = ch.physValues.size();
                                ch.physValues.resize(oldSz + int(toLoad));
                                if (!readExact(file, reinterpret_cast<char *>(ch.physValues.data() + oldSz),
                                               qint64(readBytes))) {
                                    res.error = QStringLiteral("TDMS 读取 Float64 样点失败");
                                    return res;
                                }
                            } else {
                                if (quint64(scratch.size()) < readBytes)
                                    scratch.resize(int(readBytes));
                                if (!readExact(file, scratch.data(), qint64(readBytes))) {
                                    res.error = QStringLiteral("TDMS 读取数值样点失败");
                                    return res;
                                }
                                const int oldSz = ch.physValues.size();
                                ch.physValues.resize(oldSz + int(toLoad));
                                const char *src = scratch.constData();
                                double *dst = ch.physValues.data() + oldSz;
                                for (quint64 k = 0; k < toLoad; ++k)
                                    dst[k] = decodeNumericToDouble(src + k * esz, st.dataType, bigEndian);
                            }

                            if (skipTail > 0) {
                                if (!file.seek(file.pos() + qint64(skipTail))) {
                                    res.error = QStringLiteral("TDMS 跳过段尾样点失败");
                                    return res;
                                }
                            }
                        }
                    }
                } else {
                    // Interleaved chunk path (all active channels share the same sample count per chunk)
                    if (!allNumeric) {
                        res.error = QStringLiteral("不支持交织字符串 TDMS 通道");
                        return res;
                    }
                    quint64 strideBytes = 0;
                    quint64 commonVals = 0;
                    for (const QString &p : activeRawPaths) {
                        const ObjectState &st = objects.value(p);
                        if (commonVals == 0) commonVals = st.numValues;
                        else if (st.numValues != commonVals) {
                            res.error = QStringLiteral("交织 TDMS 分段各通道样点数不一致");
                            return res;
                        }
                        strideBytes += numericElemSize(st.dataType);
                    }
                    QByteArray chunkBuf;
                    chunkBuf.resize(int(chunkBytes));
                    for (quint64 ci = 0; ci < numChunks; ++ci) {
                        if (!readExact(file, chunkBuf.data(), qint64(chunkBytes))) {
                            res.error = QStringLiteral("TDMS 读取交织数据块失败");
                            return res;
                        }
                        quint64 colOff = 0;
                        for (const QString &p : activeRawPaths) {
                            const ObjectState &st = objects.value(p);
                            const quint64 esz = numericElemSize(st.dataType);
                            if (st.channelVecIdx >= 0) {
                                TdmsChannelData &ch = res.channels[st.channelVecIdx];
                                ch.totalPointsAvailable += commonVals;
                                const quint64 already = quint64(ch.loadedPointCount());
                                quint64 toLoad = commonVals;
                                if (maxPointsPerChannel > 0) {
                                    if (already >= maxPointsPerChannel) {
                                        toLoad = 0;
                                        res.truncated = true;
                                    } else if (already + toLoad > maxPointsPerChannel) {
                                        toLoad = maxPointsPerChannel - already;
                                        res.truncated = true;
                                    }
                                }
                                if (toLoad > 0) {
                                    const char *base = chunkBuf.constData() + colOff;
                                    if (st.dataType == kTdmsTypeI16) {
                                        const int oldSz = ch.rawInt16.size();
                                        ch.rawInt16.resize(oldSz + int(toLoad));
                                        for (quint64 k = 0; k < toLoad; ++k)
                                            ch.rawInt16[oldSz + int(k)] = readScalar<qint16>(base + k * strideBytes, bigEndian);
                                    } else {
                                        const int oldSz = ch.physValues.size();
                                        ch.physValues.resize(oldSz + int(toLoad));
                                        for (quint64 k = 0; k < toLoad; ++k)
                                            ch.physValues[oldSz + int(k)] = decodeNumericToDouble(base + k * strideBytes, st.dataType, bigEndian);
                                    }
                                }
                            }
                            colOff += esz;
                        }
                    }
                }
            }
        }

        res.segmentCount += 1;
        if (nextSegOff == kUnlimitedOffset || nextSegPos <= segStart)
            break;
        segStart = nextSegPos;
    }

    if (res.segmentCount == 0) {
        res.error = QStringLiteral("TDMS 文件中未解析到有效分段");
        return res;
    }

    // Populate root metadata
    if (objects.contains(QStringLiteral("/"))) {
        const auto &rp = objects.value(QStringLiteral("/")).props;
        res.rootProperties = rp;
        propToString(rp, QStringLiteral("name"), res.fileMeta.title);
        propToString(rp, QStringLiteral("description"), res.fileMeta.description);
        propToString(rp, QStringLiteral("author"), res.fileMeta.author);
        propToString(rp, QStringLiteral("device_id"), res.fileMeta.deviceId);
        propToString(rp, QStringLiteral("board_model"), res.fileMeta.boardModel);
        propToString(rp, QStringLiteral("time_source"), res.fileMeta.timeSource);
        propToUInt64(rp, QStringLiteral("sync_uncertainty_ns"), res.fileMeta.syncUncertaintyNs);
        propToString(rp, QStringLiteral("time_scale"), res.fileMeta.timeScale);
        qint64 taiDiff = 37;
        if (propToInt64(rp, QStringLiteral("tai_minus_utc_s"), taiDiff))
            res.fileMeta.taiMinusUtcS = qint32(taiDiff);

        // Optional oscilloscope trigger properties
        qint64 trigPt = 0;
        if (propToInt64(rp, QStringLiteral("trigger_point"), trigPt)) {
            res.hasTrigger = true;
            res.triggerPoint = trigPt;
        }
        qint64 trigCh = -1;
        if (propToInt64(rp, QStringLiteral("trigger_channel"), trigCh))
            res.triggerChannel = int(trigCh);
        qint64 trigEdge = 0;
        if (propToInt64(rp, QStringLiteral("trigger_edge"), trigEdge))
            res.triggerEdge = quint8(qBound<qint64>(0, trigEdge, 255));
        propToDouble(rp, QStringLiteral("trigger_level_v"), res.triggerLevelV);
        propToBool(rp, QStringLiteral("trigger_channel_mode"), res.triggerChannelMode);
        qint64 trigEv = 0;
        if (propToInt64(rp, QStringLiteral("trigger_event"), trigEv))
            res.triggerEvent = quint8(qBound<qint64>(0, trigEv, 255));

        // Optional protocol error capture metadata
        propToString(rp, QStringLiteral("bus_kind"), res.errorBusKind);
        propToString(rp, QStringLiteral("error_type"), res.errorType);
        propToString(rp, QStringLiteral("error_summary"), res.errorSummary);
    }

    // Populate channel metadata
    quint64 maxPts = 0;
    for (int i = 0; i < res.channels.size(); ++i) {
        TdmsChannelData &ch = res.channels[i];
        const auto &cp = objects.value(ch.path).props;
        ch.properties = cp;

        propToString(cp, QStringLiteral("unit_string"), ch.unitString);
        if (ch.unitString.isEmpty()) ch.unitString = QStringLiteral("V");

        double wfInc = 0.0;
        if (propToDouble(cp, QStringLiteral("wf_increment"), wfInc) && wfInc > 0.0 && std::isfinite(wfInc)) {
            ch.sampleRateHz = 1.0 / wfInc;
        } else {
            double sr = 0.0;
            if (propToDouble(cp, QStringLiteral("sample_rate_hz"), sr) && sr > 0.0 && std::isfinite(sr))
                ch.sampleRateHz = sr;
        }

        const auto stIt = cp.constFind(QStringLiteral("wf_start_time"));
        if (stIt != cp.constEnd() && stIt->type == TdmsPropertyType::TimeStamp) {
            ch.startUtcEpochNs = TdmsWriter::niTimestampToUnixUtcNs(stIt->timestampValue);
            ch.hasStartTime = true;
        }
        propToDouble(cp, QStringLiteral("wf_start_offset"), ch.startOffsetSec);

        double slope = 0.0;
        double intercept = 0.0;
        const bool hasSlope = propToDouble(cp, QStringLiteral("NI_Scale[0]_Linear_Slope"), slope) &&
                              std::isfinite(slope) && slope != 0.0;
        const bool hasIntercept = propToDouble(cp, QStringLiteral("NI_Scale[0]_Linear_Y_Intercept"), intercept) &&
                                  std::isfinite(intercept);
        QString scaleStatus;
        propToString(cp, QStringLiteral("NI_Scaling_Status"), scaleStatus);
        if (hasSlope && (scaleStatus.isEmpty() || scaleStatus.compare(QLatin1String("unscaled"), Qt::CaseInsensitive) == 0)) {
            ch.hasLinearScale = true;
            ch.scaleVPerLsb = slope;
            ch.offsetV = hasIntercept ? intercept : 0.0;
        }

        qint64 chIdx = -1;
        if (propToInt64(cp, QStringLiteral("channel_index"), chIdx) && chIdx >= 0 && chIdx < 32) {
            ch.channelIndex = int(chIdx);
        } else {
            ch.channelIndex = parseChannelIndexFromName(ch.name);
        }

        if (!propToString(cp, QStringLiteral("channel_alias"), ch.alias)) {
            // If channel name is e.g. "CH0 · TX" or "SensorA", preserve descriptive alias
            const QString plain = QStringLiteral("CH%1").arg(ch.channelIndex);
            if (ch.channelIndex >= 0 && ch.name.startsWith(plain + QStringLiteral(" · ")))
                ch.alias = ch.name.mid(plain.size() + 3).trimmed();
            else if (ch.channelIndex < 0 && !ch.name.isEmpty())
                ch.alias = ch.name;
        }

        double rvpp = 0.0;
        if (propToDouble(cp, QStringLiteral("range_vpp"), rvpp) && rvpp > 0.0 && std::isfinite(rvpp)) {
            ch.hasHardwareRange = true;
            ch.rangeVpp = rvpp;
        }
        double prb = 1.0;
        if (propToDouble(cp, QStringLiteral("probe"), prb) && prb > 0.0 && std::isfinite(prb))
            ch.probe = prb;
        qint64 cr = 0;
        if (propToInt64(cp, QStringLiteral("card_range"), cr) && cr >= 0 && cr <= 2)
            ch.cardRange = quint8(cr);

        if (ch.totalPointsAvailable > maxPts)
            maxPts = ch.totalPointsAvailable;
    }
    res.totalPointsAvailable = maxPts;

    // Fallback trigger point from negative wf_start_offset if explicit trigger_point absent
    if (!res.hasTrigger && !res.channels.isEmpty()) {
        const auto &c0 = res.channels.first();
        if (c0.sampleRateHz > 0.0 && c0.startOffsetSec < -1e-12 && std::isfinite(c0.startOffsetSec)) {
            const qint64 inferredTrig = qint64(std::llround(-c0.startOffsetSec * c0.sampleRateHz));
            if (inferredTrig > 0 && quint64(inferredTrig) < c0.totalPointsAvailable) {
                res.hasTrigger = true;
                res.triggerPoint = inferredTrig;
            }
        }
    }

    res.valid = true;
    return res;
}
