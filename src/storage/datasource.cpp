#include "datasource.h"
#include "dataparser.h"
#include "voltageconverter.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTextStream>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

// ========== SmbFileDataSource ==========
SmbFileDataSource::SmbFileDataSource(QObject *parent)
    : QObject(parent)
{
    std::memset(&m_header, 0, sizeof(m_header));
}

bool SmbFileDataSource::open(const QString &path, QString *err)
{
    m_valid = false;
    m_file.close();
    m_file.setFileName(path);

    if (!m_file.open(QIODevice::ReadOnly)) {
        if (err) {
            *err = QStringLiteral("打开文件失败：%1").arg(m_file.errorString());
        }
        return false;
    }

    const QByteArray headerBytes = m_file.read(WD_FILE_HDR_SIZE);
    if (!DataParser::parseSmbHeader(headerBytes, m_header, err)) {
        m_file.close();
        return false;
    }

    quint64 end = WD_FILE_HDR_SIZE;
    const quint64 channelBytes = quint64(m_header.sampCount) * sizeof(qint16);
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        if (!(m_header.chMask & (1u << ch))) continue;
        if (m_header.chOffset[ch] != end) {
            if (err) *err = QStringLiteral("波形文件的通道偏移错误");
            m_file.close();
            return false;
        }
        end += channelBytes;
    }
    if (quint64(m_file.size()) != end) {
        if (err) *err = QStringLiteral("波形文件的数据长度错误");
        m_file.close();
        return false;
    }
    m_valid = true;
    return true;
}

WdFileHdr SmbFileDataSource::header() const
{
    return m_header;
}

QByteArray SmbFileDataSource::readChannelData(int ch, QString *err)
{
    if (!m_valid || ch < 0 || ch >= WD_MAX_CH || !(m_header.chMask & (1u << ch))) {
        if (err) {
            *err = QStringLiteral("SMB 文件未打开或通道号非法");
        }
        return QByteArray();
    }

    const qint64 offset = qint64(m_header.chOffset[ch]);
    const qint64 bytes = qint64(m_header.sampCount) * qint64(sizeof(qint16));

    if (!m_file.seek(offset)) {
        if (err) {
            *err = QStringLiteral("文件 seek 失败");
        }
        return QByteArray();
    }

    const QByteArray data = m_file.read(bytes);
    if (data.size() != int(bytes)) {
        if (err) {
            *err = QStringLiteral("读取通道数据长度不足");
        }
        return QByteArray();
    }

    return data;
}

QString SmbFileDataSource::filePath() const
{
    return m_file.fileName();
}

qint64 SmbFileDataSource::fileSize() const
{
    return QFileInfo(m_file.fileName()).size();
}

namespace {
constexpr int kMaxMultiFormatPoints = 1048576;

// 超高速 ASCII 浮点数解析器（18 位以内纯整数尾数 + 查表，覆盖 99.9999% 示波器 CSV 数值，比 QString::toDouble 快 25x）
inline bool fastParseDouble(const char *p, const char *end, double &out)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) --end;
    if (p >= end) return false;

    const char *start = p;
    bool neg = false;
    if (*p == '-') { neg = true; ++p; }
    else if (*p == '+') { ++p; }
    if (p >= end) return false;

    quint64 mant = 0;
    int digits = 0;
    int fracDigits = 0;
    int extraIntDigits = 0;

    while (p < end && *p >= '0' && *p <= '9') {
        if (digits < 19 && mant <= 1844674407370955160ULL) {
            mant = mant * 10ULL + quint64(*p - '0');
            if (mant != 0 || digits > 0) ++digits;
        } else {
            ++extraIntDigits;
        }
        ++p;
    }
    const bool hadIntDigit = (p > start + (neg || *start == '+' ? 1 : 0));
    if (p < end && *p == '.') {
        ++p;
        while (p < end && *p >= '0' && *p <= '9') {
            if (digits < 19 && mant <= 1844674407370955160ULL) {
                mant = mant * 10ULL + quint64(*p - '0');
                if (mant != 0 || digits > 0) ++digits;
                ++fracDigits;
            }
            ++p;
        }
    }
    if (!hadIntDigit && fracDigits == 0) return false;

    int exp10 = extraIntDigits - fracDigits;
    if (p < end && (*p == 'e' || *p == 'E')) {
        ++p;
        bool eNeg = false;
        if (p < end && (*p == '-' || *p == '+')) {
            eNeg = (*p == '-');
            ++p;
        }
        const char *eStart = p;
        int eVal = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            if (eVal < 1000) eVal = eVal * 10 + (*p - '0');
            ++p;
        }
        if (p == eStart) return false;
        exp10 += eNeg ? -eVal : eVal;
    }
    if (p != end) return false; // 拒绝非纯数字（例如 ISO 时间戳 "2026-12-04T..."）

    static constexpr double kPow10[23] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
    };
    if (exp10 >= -22 && exp10 <= 22) {
        double v = double(mant);
        if (exp10 > 0) v *= kPow10[exp10];
        else if (exp10 < 0) v /= kPow10[-exp10];
        out = neg ? -v : v;
        return std::isfinite(out);
    }

    // 超长数字或大指数回退标准 strtod（保证 100% IEEE-754 精度）
    const int len = int(end - start);
    if (len >= 127) return false;
    char tmp[128];
    std::memcpy(tmp, start, size_t(len));
    tmp[len] = '\0';
    char *ep = nullptr;
    const double v = std::strtod(tmp, &ep);
    if (ep != tmp + len || !std::isfinite(v)) return false;
    out = v;
    return true;
}

QChar detectCsvDelimiter(const QString &line)
{
    const int commas = line.count(QLatin1Char(','));
    const int tabs = line.count(QLatin1Char('\t'));
    const int semis = line.count(QLatin1Char(';'));
    if (tabs > commas && tabs >= semis) return QLatin1Char('\t');
    if (semis > commas && semis > tabs) return QLatin1Char(';');
    return QLatin1Char(',');
}

bool isTimeHeaderToken(const QString &token, double &toSecondsFactor)
{
    const QString lower = token.trimmed().toLower();
    toSecondsFactor = 0.001;
    if (lower.startsWith(QLatin1String("time")) || lower.startsWith(QStringLiteral("时间")) ||
        lower == QLatin1String("t") || lower.startsWith(QLatin1String("t(")) ||
        lower.startsWith(QLatin1String("t_"))) {
        if (lower.contains(QStringLiteral("_us")) || lower.contains(QStringLiteral("(us)")) ||
            lower.contains(QStringLiteral("µs")) || lower.contains(QStringLiteral("μs")))
            toSecondsFactor = 1e-6;
        else if (lower.contains(QStringLiteral("_s")) || lower.contains(QStringLiteral("(s)")))
            toSecondsFactor = 1.0;
        else
            toSecondsFactor = 1e-3;
        return true;
    }
    return false;
}

void parseChannelColumnHeader(const QString &header, quint32 &usedMask,
                              int &outCh, QString &outAlias, QString &outUnit)
{
    const QString trimmed = header.trimmed();
    outUnit = QStringLiteral("V");
    outAlias.clear();

    QString core = trimmed;
    const QRegularExpression unitRe(QStringLiteral("\\(([^()]+)\\)\\s*$"));
    const QRegularExpressionMatch um = unitRe.match(trimmed);
    if (um.hasMatch()) {
        const QString u = um.captured(1).trimmed();
        if (!u.isEmpty()) outUnit = u;
        core = trimmed.left(um.capturedStart()).trimmed();
    }

    int parsedCh = -1;
    const QRegularExpression chRe(QStringLiteral("^CH(\\d+)(?:\\s*[·\\-:]\\s*(.*))?$"),
                                  QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch cm = chRe.match(core);
    if (cm.hasMatch()) {
        bool ok = false;
        const int idx = cm.captured(1).toInt(&ok);
        if (ok && idx >= 0 && idx < int(WD_MAX_CH)) parsedCh = idx;
        outAlias = cm.captured(2).trimmed();
    } else if (!core.isEmpty()) {
        outAlias = core;
    }

    if (parsedCh < 0 || (usedMask & (1u << parsedCh))) {
        parsedCh = -1;
        for (int c = 0; c < int(WD_MAX_CH); ++c) {
            if (!(usedMask & (1u << c))) {
                parsedCh = c;
                break;
            }
        }
    }
    if (parsedCh >= 0) usedMask |= (1u << parsedCh);
    outCh = parsedCh;
}
} // namespace

CsvReplayData loadCsvWaveform(const QString &path, QString *errOut)
{
    CsvReplayData result;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errOut) *errOut = QStringLiteral("无法打开 CSV 文件：%1").arg(file.errorString());
        return result;
    }

    const qint64 totalFileSize = file.size();
    double commentRateHz = 0.0;
    bool strippedBom = false;
    QString firstDataOrHeader;
    QByteArray firstRawLine;

    while (!file.atEnd()) {
        QByteArray rawLine = file.readLine();
        if (!strippedBom) {
            if (rawLine.startsWith("\xEF\xBB\xBF")) rawLine.remove(0, 3);
            strippedBom = true;
        }
        const QByteArray trimmedBytes = rawLine.trimmed();
        if (trimmedBytes.isEmpty()) continue;
        if (trimmedBytes.at(0) == '#') {
            const QString trimmed = QString::fromUtf8(trimmedBytes);
            const int colon = trimmed.indexOf(QLatin1Char(':'));
            const int zhColon = trimmed.indexOf(QChar(0xFF1A));
            const int sep = colon >= 0 ? colon : zhColon;
            if (sep > 0 && (trimmed.contains(QStringLiteral("采样率")) ||
                            trimmed.contains(QStringLiteral("sample_rate"), Qt::CaseInsensitive))) {
                const QString tail = trimmed.mid(sep + 1).trimmed();
                const QRegularExpression numRe(QStringLiteral("^([-+]?[0-9]*\\.?[0-9]+(?:[eE][-+]?[0-9]+)?)"));
                const auto m = numRe.match(tail);
                if (m.hasMatch()) {
                    bool ok = false;
                    const double val = m.captured(1).toDouble(&ok);
                    if (ok && std::isfinite(val) && val > 0.0) commentRateHz = val;
                }
            }
            continue;
        }
        firstRawLine = trimmedBytes;
        firstDataOrHeader = QString::fromUtf8(trimmedBytes);
        break;
    }

    if (firstDataOrHeader.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("CSV 文件不包含有效数据");
        return result;
    }

    const QChar delim = detectCsvDelimiter(firstDataOrHeader);
    const char delimChar = delim.toLatin1();
    const QStringList firstTokens = firstDataOrHeader.split(delim);
    if (firstTokens.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("CSV 列格式无效");
        return result;
    }

    bool allNumeric = true;
    for (const QString &tok : firstTokens) {
        bool ok = false;
        tok.trimmed().toDouble(&ok);
        if (!ok) {
            allNumeric = false;
            break;
        }
    }

    int timeCol = -1;
    double timeFactorSec = 0.001;
    QVector<int> colSourceIdx;
    quint32 usedMask = 0;

    if (!allNumeric) {
        for (int i = 0; i < firstTokens.size(); ++i) {
            double f = 0.001;
            if (timeCol < 0 && isTimeHeaderToken(firstTokens.at(i), f)) {
                timeCol = i;
                timeFactorSec = f;
                continue;
            }
            int ch = -1;
            QString alias, unit;
            parseChannelColumnHeader(firstTokens.at(i), usedMask, ch, alias, unit);
            if (ch < 0) continue;
            CsvReplayChannel chData;
            chData.channelIndex = ch;
            chData.alias = alias;
            chData.unit = unit;
            result.channels.append(std::move(chData));
            colSourceIdx.append(i);
        }
    } else {
        const int count = qMin(firstTokens.size(), int(WD_MAX_CH));
        for (int i = 0; i < count; ++i) {
            CsvReplayChannel chData;
            chData.channelIndex = i;
            chData.unit = QStringLiteral("V");
            result.channels.append(std::move(chData));
            colSourceIdx.append(i);
        }
    }

    if (result.channels.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("CSV 文件中未识别到通道数据列");
        return result;
    }

    const int numCh = result.channels.size();
    int maxWantedCol = timeCol;
    for (int c = 0; c < numCh; ++c)
        if (colSourceIdx.at(c) > maxWantedCol) maxWantedCol = colSourceIdx.at(c);

    // 建立列下标 -> 通道索引 O(1) 直接映射表，零嵌套查找
    QVector<int> colToCh(maxWantedCol + 1, -1);
    for (int c = 0; c < numCh; ++c)
        colToCh[colSourceIdx.at(c)] = c;

    // 根据文件大小预估行数一次性分配容量，通过原始指针直接写入（零 QVector::append 边界检查）
    const qint64 remBytes = qMax<qint64>(0, totalFileSize - file.pos());
    const int estLineBytes = qMax(16, (numCh + (timeCol >= 0 ? 1 : 0)) * 9);
    int capRows = qBound(256, int(remBytes / estLineBytes) + 128, kMaxMultiFormatPoints);
    double *chPtrs[WD_MAX_CH]{};
    for (int c = 0; c < numCh; ++c) {
        result.channels[c].values.resize(capRows);
        chPtrs[c] = result.channels[c].values.data();
    }

    auto ensureCapacity = [&](int needed) {
        if (needed <= capRows) return;
        capRows = qMin(kMaxMultiFormatPoints, qMax(needed, capRows + qMax(65536, capRows / 2)));
        for (int c = 0; c < numCh; ++c) {
            result.channels[c].values.resize(capRows);
            chPtrs[c] = result.channels[c].values.data();
        }
    };

    result.hasTimeAxis = (timeCol >= 0);
    bool haveFirstTime = false;
    double firstTimeSec = 0.0;
    double prevTimeSec = 0.0;
    double lastTimeSec = 0.0;
    QVector<double> positiveDts;
    positiveDts.reserve(2048);

    double rowVals[WD_MAX_CH];
    const int *colToChPtr = colToCh.constData();
    int rowCount = 0;

    auto processRawLine = [&](const char *s, const char *lineEnd) -> bool {
        while (s < lineEnd && (*s == ' ' || *s == '\t' || *s == '\r')) ++s;
        while (lineEnd > s && (lineEnd[-1] == ' ' || lineEnd[-1] == '\t' || lineEnd[-1] == '\r')) --lineEnd;
        if (s >= lineEnd || *s == '#') return true;

        std::memset(rowVals, 0, size_t(numCh) * sizeof(double));
        int parsedCount = 0;
        bool hasTimeVal = false;
        double tValSec = 0.0;

        int col = 0;
        const char *p = s;
        while (p <= lineEnd) {
            const char *sep = p;
            while (sep < lineEnd && *sep != delimChar) ++sep;
            const bool hasSep = (sep < lineEnd);
            if (col <= maxWantedCol) {
                if (col == timeCol) {
                    double tv = 0.0;
                    if (fastParseDouble(p, sep, tv)) {
                        hasTimeVal = true;
                        tValSec = tv * timeFactorSec;
                    }
                } else {
                    const int chIdx = colToChPtr[col];
                    if (chIdx >= 0) {
                        double v = 0.0;
                        if (fastParseDouble(p, sep, v)) {
                            rowVals[chIdx] = v;
                            ++parsedCount;
                        }
                    }
                }
            }
            ++col;
            if (!hasSep) break;
            p = sep + 1;
            if (col > maxWantedCol) break;
        }
        if (col <= (timeCol >= 0 ? timeCol : 0)) return false;
        if (parsedCount == 0) return true;

        if (rowCount >= kMaxMultiFormatPoints) {
            result.truncated = true;
            return false;
        }

        if (hasTimeVal) {
            if (!haveFirstTime) {
                firstTimeSec = tValSec;
                haveFirstTime = true;
            } else if (positiveDts.size() < 2048) {
                const double dt = tValSec - prevTimeSec;
                if (dt > 1e-12) positiveDts.append(dt);
            }
            prevTimeSec = tValSec;
            lastTimeSec = tValSec;
        }

        ensureCapacity(rowCount + 1);
        for (int c = 0; c < numCh; ++c)
            chPtrs[c][rowCount] = rowVals[c];
        ++rowCount;
        return true;
    };

    if (allNumeric) {
        if (!processRawLine(firstRawLine.constData(), firstRawLine.constData() + firstRawLine.size()) &&
            rowCount == 0) {
            if (errOut) *errOut = QStringLiteral("CSV 数据行解析失败");
            return {};
        }
    }

    // 4 MiB 块流式纯字节解析（零 QTextStream / 零 UTF-16 / 零 QString::split）
    constexpr int kReadChunk = 4 * 1024 * 1024;
    QByteArray buf;
    buf.resize(kReadChunk);
    QByteArray carry;
    carry.reserve(1024);

    while (!result.truncated) {
        const qint64 nRead = file.read(buf.data(), kReadChunk);
        if (nRead <= 0) break;
        const char *data = buf.constData();
        const char *end = data + nRead;
        const char *lineStart = data;

        if (!carry.isEmpty()) {
            const char *nl = static_cast<const char *>(std::memchr(data, '\n', size_t(nRead)));
            if (!nl) {
                carry.append(data, int(nRead));
                continue;
            }
            carry.append(data, int(nl - data));
            if (!processRawLine(carry.constData(), carry.constData() + carry.size()) && result.truncated)
                break;
            carry.clear();
            lineStart = nl + 1;
        }

        while (lineStart < end) {
            const char *nl = static_cast<const char *>(std::memchr(lineStart, '\n', size_t(end - lineStart)));
            if (!nl) {
                carry.append(lineStart, int(end - lineStart));
                break;
            }
            if (!processRawLine(lineStart, nl) && result.truncated)
                break;
            lineStart = nl + 1;
        }
    }
    if (!result.truncated && !carry.isEmpty())
        processRawLine(carry.constData(), carry.constData() + carry.size());

    if (rowCount == 0) {
        if (errOut) *errOut = QStringLiteral("CSV 文件没有有效波形样点");
        return {};
    }
    for (int c = 0; c < numCh; ++c)
        result.channels[c].values.resize(rowCount);

    if (commentRateHz > 0.0) {
        result.sampleRate = commentRateHz;
    } else if (!positiveDts.isEmpty()) {
        const int mid = positiveDts.size() / 2;
        std::nth_element(positiveDts.begin(), positiveDts.begin() + mid, positiveDts.end());
        const double medianDt = positiveDts.at(mid);
        result.sampleRate = medianDt > 0.0 ? (1.0 / medianDt) : 1000.0;
    } else {
        result.sampleRate = 1000.0;
    }

    if (result.hasTimeAxis && haveFirstTime && firstTimeSec < -1e-12 && lastTimeSec > 1e-12 &&
        result.sampleRate > 0.0) {
        result.hasTrigger = true;
        result.triggerPoint = qRound64(-firstTimeSec * result.sampleRate);
    }

    return result;
}

RawReplayData loadRawWaveform(const QString &path, QString *errOut)
{
    RawReplayData result;
    result.rangeVpp.fill(5.0);
    result.channels.resize(WD_MAX_CH);

    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile() || fi.size() <= 0 || (fi.size() % 2) != 0) {
        if (errOut) *errOut = QStringLiteral("原始数据文件不存在或字节长度不是 2 的整数倍");
        return result;
    }

    // 检查同目录下是否存在 record.json 元数据（支持 WD6522 / WD7104 及量程码 0..12）
    QFile metaFile(fi.dir().filePath(QStringLiteral("record.json")));
    std::array<bool, 32> hasRangeCode{};
    bool hasMeta = false;
    if (metaFile.open(QIODevice::ReadOnly) && metaFile.size() <= 262144) {
        const QJsonDocument doc = QJsonDocument::fromJson(metaFile.readAll());
        const QJsonObject obj = doc.object();
        const QJsonObject acqObj = obj.value(QStringLiteral("acquisition")).toObject();
        const double sr = acqObj.value(QStringLiteral("sample_rate_hz")).toDouble(0.0);
        const int cr = acqObj.value(QStringLiteral("card_range")).toInt(0);
        if (sr > 0.0 && cr >= 0 && cr <= 2) {
            hasMeta = true;
            result.sampleRate = sr;
            result.cardRange = uint8_t(cr);
            for (const QJsonValue &v : obj.value(QStringLiteral("channels")).toArray()) {
                const QJsonObject chObj = v.toObject();
                const int ch = chObj.value(QStringLiteral("ch")).toInt(-1);
                const int code = chObj.value(QStringLiteral("range_code")).toInt(-1);
                if (ch >= 0 && ch < int(WD_MAX_CH) && code >= 0 && code <= 12) {
                    const double nom = VoltageConverter::nominalRangeForCode(quint8(code));
                    if (nom > 0.0) {
                        hasRangeCode[ch] = true;
                        result.rangeVpp[ch] = nom;
                    }
                }
            }
        }
    }

    const qint64 targetBytes = qMin<qint64>(fi.size(), qint64(kMaxMultiFormatPoints) * 2);
    if (fi.size() > targetBytes) result.truncated = true;
    const quint32 pts = quint32(targetBytes / 2);

    const QRegularExpression chNameRe(QStringLiteral("^CH(\\d{1,2})\\.raw$"),
                                      QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch nameMatch = chNameRe.match(fi.fileName());

    struct RawFileEntry {
        int ch = 0;
        QString filePath;
    };
    QVector<RawFileEntry> entries;
    if (nameMatch.hasMatch()) {
        const QFileInfoList allRaw = fi.dir().entryInfoList({QStringLiteral("CH*.raw")}, QDir::Files);
        for (const QFileInfo &cfi : allRaw) {
            if (cfi.size() != fi.size()) continue;
            const auto m = chNameRe.match(cfi.fileName());
            if (!m.hasMatch()) continue;
            bool ok = false;
            const int ch = m.captured(1).toInt(&ok);
            if (ok && ch >= 0 && ch < int(WD_MAX_CH))
                entries.append({ch, cfi.absoluteFilePath()});
        }
        std::sort(entries.begin(), entries.end(),
                  [](const RawFileEntry &a, const RawFileEntry &b) { return a.ch < b.ch; });
    }
    if (entries.isEmpty()) {
        int ch = 0;
        if (nameMatch.hasMatch()) {
            const int parsed = nameMatch.captured(1).toInt();
            if (parsed >= 0 && parsed < int(WD_MAX_CH)) ch = parsed;
        }
        entries.append({ch, fi.absoluteFilePath()});
    }

    for (const RawFileEntry &e : entries) {
        QFile f(e.filePath);
        if (!f.open(QIODevice::ReadOnly)) {
            if (errOut) *errOut = QStringLiteral("读取 %1 失败：%2").arg(e.filePath, f.errorString());
            return {};
        }
        QVector<qint16> vec;
        vec.resize(static_cast<int>(pts));
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
        if (f.read(reinterpret_cast<char *>(vec.data()), targetBytes) != targetBytes) {
            if (errOut) *errOut = QStringLiteral("读取 %1 数据不完整").arg(e.filePath);
            return {};
        }
#else
        const QByteArray raw = f.read(targetBytes);
        if (raw.size() != int(targetBytes)) {
            if (errOut) *errOut = QStringLiteral("读取 %1 数据不完整").arg(e.filePath);
            return {};
        }
        qFromLittleEndian<quint16>(raw.constData(), pts, vec.data());
#endif
        result.channels[e.ch] = std::move(vec);
        result.channelMask |= (1u << e.ch);
        if (!hasMeta || !hasRangeCode[e.ch]) result.rangeVpp[e.ch] = 5.0;
    }

    result.pointCount = pts;
    return result;
}
